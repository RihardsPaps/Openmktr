#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Persistent, version-independent build workspaces and idle compression."""

import argparse
from contextlib import ExitStack, contextmanager, nullcontext
import fcntl
import hashlib
import io
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import time


SCHEMA = 1
DEFAULT_COMPRESSION = "xz"
ARCHIVES = {"xz": "content.tar.xz", "zstd": "content.tar.zst"}
CONFIG_ENV = ("CC", "CXX", "CPP", "LD", "AR", "AS", "NM", "RANLIB",
              "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "CHOST", "CBUILD",
              "CTARGET", "SYSROOT", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
              "USE", "ABI", "LLVM", "LLVM_IAS", "ARCH", "CROSS_COMPILE")


class WorkspaceBusy(RuntimeError):
    pass


class WorkspaceCommandError(RuntimeError):
    def __init__(self, status):
        super().__init__(f"workspace command failed with status {status}")
        self.status = status


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def atomic_json(path, value):
    fd, name = tempfile.mkstemp(prefix=".state-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(encoded(value) + b"\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    finally:
        Path(name).unlink(missing_ok=True)


def metadata_file(path, *, writable=False, create=False):
    """Reading metadata or acquiring a lock must never block on a FIFO."""
    if path.is_symlink():
        raise RuntimeError(f"workspace metadata must not be a symlink: {path}")
    flags = os.O_NOFOLLOW | os.O_NONBLOCK | (os.O_RDWR if writable else os.O_RDONLY)
    fd = os.open(path, flags | (os.O_CREAT if create else 0), 0o600)
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise RuntimeError(f"workspace metadata must be a regular file: {path}")
    return os.fdopen(fd, "r+b" if writable else "rb")


def read_json(path):
    with metadata_file(path) as stream:
        return json.load(stream)


def identity(s):
    return [s.st_dev, s.st_ino, s.st_mode, s.st_size, s.st_mtime_ns, s.st_ctime_ns]


def remove_owned(path, owner):
    if path == owner or not path.resolve().is_relative_to(owner.resolve()):
        # A symlink is removed as a link, never followed out of the workspace.
        if path.is_symlink() and path.parent.resolve().is_relative_to(owner.resolve()):
            path.unlink()
            return
        raise RuntimeError(f"refusing removal outside managed workspace: {path}")
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.exists():
        shutil.rmtree(path)


@contextmanager
def locked(path, nonblocking=False, *, create=True):
    with metadata_file(path, writable=True, create=create) as stream:
        fcntl.flock(stream, fcntl.LOCK_EX | (fcntl.LOCK_NB if nonblocking else 0))
        yield


@contextmanager
def synchronization_staging(workspace):
    staging = workspace / ".sync"
    if staging.exists() or staging.is_symlink():
        remove_owned(staging, workspace)
    staging.mkdir()
    try:
        yield
    finally:
        if staging.exists() or staging.is_symlink():
            remove_owned(staging, workspace)


def require_synchronized(state):
    if state.get("sync_pending"):
        raise RuntimeError("source synchronization incomplete; rerun with --source before building or packing")


def private_metadata_directory(path, *, readonly=False):
    if path.is_symlink():
        raise RuntimeError("workspace metadata directory must not be a symlink")
    info = path.stat()
    if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or
            stat.S_IMODE(info.st_mode) & 0o022):
        raise RuntimeError("workspace metadata must belong to the build user and not be writable by other users")
    # Child commands may choose a permissive umask; keep their data behind
    # a private parent even when this is an existing cache.
    if not readonly and stat.S_IMODE(info.st_mode) != 0o700:
        path.chmod(0o700)


def portage_lock(builddir):
    path = Path(builddir)
    return path.parent / ("." + path.name + ".portage_lockfile")


def owner_busy(path):
    """Portage uses lockf, with flock as its documented platform fallback."""
    try:
        stream = metadata_file(Path(path))
    except FileNotFoundError:
        return False
    with stream:
        for lock in (fcntl.lockf, fcntl.flock):
            try:
                lock(stream, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
    return False


def check_owner(state, owner=None):
    previous = state.get("owner")
    if previous and previous != owner and owner_busy(previous):
        raise WorkspaceBusy(f"workspace belongs to an active Portage build: {previous}")


def tree_entries(root):
    for directory, dirs, files in os.walk(root, followlinks=False):
        parent = Path(directory)
        for name in sorted(dirs + files):
            path = parent / name
            relative = path.relative_to(root).as_posix()
            if "\n" in relative or "\r" in relative:
                raise RuntimeError("workspace input names cannot contain newlines")
            s = path.lstat()
            if stat.S_ISLNK(s.st_mode):
                record = dict(kind="link", target=os.readlink(path))
            elif stat.S_ISDIR(s.st_mode):
                record = dict(kind="dir")
            elif stat.S_ISREG(s.st_mode):
                record = dict(kind="file", links=s.st_nlink)
            else:
                raise RuntimeError(f"cannot retain special file: {path}")
            record.update(mode=stat.S_IMODE(s.st_mode), mtime_ns=s.st_mtime_ns,
                          identity=identity(s))
            yield relative, record


def synchronize(source, destination, state, workspace, force=False):
    source = source.resolve(strict=True)
    if workspace.resolve().is_relative_to(source) or source.is_relative_to(workspace.resolve()):
        raise RuntimeError("source and managed workspace must not overlap")
    if not source.is_dir():
        raise RuntimeError("--source must be a prepared source directory")
    destination.mkdir(parents=True, exist_ok=True)
    records = dict(tree_entries(source))
    manifest_path = workspace / "inputs.json"
    has_manifest = manifest_path.exists()
    old = read_json(manifest_path) if has_manifest else {}
    old_links = {name: item["target"] for name, item in old.items() if item["kind"] == "link"}
    new_links = {name: item["target"] for name, item in records.items() if item["kind"] == "link"}
    if has_manifest and old_links != new_links:
        # Make and Ninja stat the referent, not the link. A new referent may
        # predate every retained output, even for links to whole directories
        # or external files whose timestamps we must not modify. Start cold
        # at the same paths instead of silently reusing those outputs.
        remove_owned(workspace / "content", workspace)
        destination.mkdir(parents=True)
        (workspace / "content/build").mkdir()
        state.pop("configured", None)
    # Record newly introduced input names before publishing any of them.
    # After interruption, a different prepared release can then remove those
    # inputs instead of mistaking them for retained generated outputs.
    if not records.keys() <= old.keys():
        atomic_json(manifest_path, records | old)
    copied = copied_bytes = 0
    same_source = not force and state.get("source") == str(source)
    newest = None
    timestamp_ranks = {}
    for name in sorted(old.keys() - records.keys(), key=lambda p: (-p.count("/"), p)):
        target = destination / name
        if old[name]["kind"] == "dir" and target.is_dir() and not target.is_symlink():
            if not target.resolve().is_relative_to(workspace.resolve()):
                raise RuntimeError(f"refusing removal outside managed workspace: {target}")
            try:
                target.rmdir()
            except OSError:
                pass  # Retain unrelated generated files inside old directories.
        else:
            remove_owned(target, workspace)
    # tree_entries walks top down, so parents are established before children.
    for name, item in records.items():
        origin, target = source / name, destination / name
        previous = old.get(name, {})
        if item["kind"] == "file":
            cached = same_source and previous.get("identity") == item["identity"]
            item["sha256"] = previous["sha256"] if cached else digest(origin)
        try:
            s = target.lstat()
        except FileNotFoundError:
            pass
        else:
            # Keep build-generated changes to a distributed file when its
            # incoming bytes are unchanged. Recovery must restore the source.
            if ((item["kind"] == "dir" and stat.S_ISDIR(s.st_mode)) or
                    (item["kind"] == "file" and stat.S_ISREG(s.st_mode) and
                     not force and previous.get("sha256") == item["sha256"])):
                if ((force or previous.get("mode") != item["mode"]) and
                        stat.S_IMODE(s.st_mode) != item["mode"]):
                    os.chmod(target, item["mode"])
                continue
            if stat.S_IMODE(s.st_mode) == item["mode"]:
                if item["kind"] == "link" and stat.S_ISLNK(s.st_mode) and os.readlink(target) == item["target"]:
                    continue
                if item["kind"] == "file" and not force and stat.S_ISREG(s.st_mode) and digest(target) == item["sha256"]:
                    continue
            remove_owned(target, workspace)
        if item["kind"] == "dir":
            target.mkdir()
            os.chmod(target, item["mode"])
        elif item["kind"] == "link":
            target.symlink_to(item["target"])
        else:
            if newest is None:
                newest = time.time_ns()
                for _, entry in tree_entries(workspace / "content"):
                    newest = max(newest, entry["mtime_ns"])
                newest += 1000
                timestamp_ranks = {value: rank for rank, value in enumerate(sorted({
                    record["mtime_ns"] for record in records.values() if record["kind"] == "file"}))}
            # Preserve input age ordering and ties, including distributed
            # generated sources. Microseconds remain distinct to the
            # direct executor's floating-point timestamp comparisons.
            stamp = newest + 1000 * timestamp_ranks[item["mtime_ns"]]
            with tempfile.NamedTemporaryFile(prefix=".input-", dir=workspace / ".sync", delete=False) as out:
                with origin.open("rb") as incoming:
                    shutil.copyfileobj(incoming, out)
            os.chmod(out.name, item["mode"])
            os.utime(out.name, ns=(stamp, stamp))
            os.replace(out.name, target)
            copied += 1
            copied_bytes += item["identity"][3]
    if not has_manifest or force or records != old:
        atomic_json(manifest_path, records)
        state["source_digest"] = hashlib.sha256(encoded({
            k: {f: v[f] for f in ("kind", "mode", "sha256", "target") if f in v}
            for k, v in records.items()})).hexdigest()
    state["source"] = str(source)
    state["input_count"] = len(records)
    files = [item for item in records.values() if item["kind"] == "file"]
    state["last_sync"] = dict(
        reason=("recovery" if force else "new profile" if not has_manifest else
                "symlink change" if old_links != new_links else "incremental"),
        copied_files=copied, copied_bytes=copied_bytes, retained_files=len(files) - copied,
        retained_bytes=sum(item["identity"][3] for item in files) - copied_bytes,
        removed_entries=len(old.keys() - records.keys()))


def has_zstd_module():
    try:
        from compression import zstd
        return True
    except ImportError:
        return False


@contextmanager
def workspace_archive(path, compression=None):
    writing = compression is not None
    if not writing:
        with path.open("rb") as stream:
            compression = "zstd" if stream.read(4) == b"\x28\xb5\x2f\xfd" else "xz"
    if compression != "zstd" or has_zstd_module():
        options = dict(format=tarfile.PAX_FORMAT) if writing else {}
        if writing:
            options.update(dict(preset=6) if compression == "xz" else dict(level=3))
        mode = ("w:xz" if compression == "xz" else "w:zst") if writing else "r:*"
        with tarfile.open(path, mode, **options) as archive:
            yield archive
        return
    # Alpine's stable Python omits _zstd. Keep the same archive format through
    # its distribution compressor; the reference path still uses Python's module.
    compressor = shutil.which("zstd")
    if not compressor:
        raise RuntimeError("Zstandard requires Python's compression.zstd module or the zstd command")
    # A private, unnamed spool avoids pipe deadlocks and is removed on signals
    # and exceptions. Verification and publication remain in the caller.
    with tempfile.TemporaryFile(dir=path.parent) as spool:
        if writing:
            with tarfile.open(fileobj=spool, mode="w:", format=tarfile.PAX_FORMAT) as archive:
                yield archive
            spool.seek(0)
            with path.open("wb") as output:
                status = subprocess.run([compressor, "-q", "-3", "-c"], stdin=spool,
                                        stdout=output, stderr=subprocess.PIPE)
        else:
            with path.open("rb") as incoming:
                status = subprocess.run([compressor, "-q", "-d", "-c"], stdin=incoming,
                                        stdout=spool, stderr=subprocess.PIPE)
            if status.returncode == 0:
                spool.seek(0)
                with tarfile.open(fileobj=spool, mode="r:") as archive:
                    yield archive
        if status.returncode:
            raise RuntimeError("Zstandard command failed: " + status.stderr.decode(errors="replace").strip())


def pack(workspace, state, compression=DEFAULT_COMPRESSION):
    check_owner(state)
    require_synchronized(state)
    if state.get("packed"):
        stored_format = state.get("archive_format", "xz")
        if stored_format not in ARCHIVES:
            raise RuntimeError("unsupported workspace archive format")
        return dict(already_packed=True, compression=stored_format)
    content = workspace / "content"
    entries = dict(tree_entries(content))
    if any(item.get("links", 1) > 1 for item in entries.values()):
        raise RuntimeError("cannot compress hard-linked files without changing their inode relationships")
    fd, temporary = tempfile.mkstemp(prefix=".archive-", dir=workspace)
    os.close(fd)
    original_bytes = 0
    try:
        with workspace_archive(Path(temporary), compression) as archive:
            for name, item in sorted(entries.items()):
                path = content / name
                member = tarfile.TarInfo("payload/" + name)
                member.mode = item["mode"]
                member.pax_headers["mtime"] = f"{item['mtime_ns'] // 10**9}.{item['mtime_ns'] % 10**9:09d}"
                if item["kind"] == "dir":
                    member.type = tarfile.DIRTYPE
                    archive.addfile(member)
                elif item["kind"] == "link":
                    member.type = tarfile.SYMTYPE
                    member.linkname = item["target"]
                    archive.addfile(member)
                else:
                    member.size = item["identity"][3]
                    original_bytes += member.size
                    item["sha256"] = digest(path)
                    with path.open("rb") as stream:
                        archive.addfile(member, stream)
            input_path = workspace / "inputs.json"
            manifest = encoded(dict(entries=entries, inputs=read_json(input_path) if input_path.exists() else {}))
            member = tarfile.TarInfo("manifest.json")
            member.size = len(manifest)
            archive.addfile(member, io.BytesIO(manifest))
        # Read every archived byte back before removing the expanded tree.
        # A concurrent external write or an interrupted archive cannot destroy
        # the only usable copy of the workspace.
        restore_archive(Path(temporary))
        archive_path = workspace / ARCHIVES[compression]
        checksum = digest(Path(temporary))
        os.replace(temporary, archive_path)
        state.update(packed=True, archive_sha256=checksum, archive_format=compression,
                     original_bytes=original_bytes)
        atomic_json(workspace / "state.json", state)
        detached = workspace / ".packed-content"
        if detached.exists():
            remove_owned(detached, workspace)
        content.rename(detached)
        # Portage checks S before pre-phase hooks can restore its contents.
        (content / "source").mkdir(parents=True)
        remove_owned(detached, workspace)
        (workspace / "inputs.json").unlink(missing_ok=True)
        return dict(original_bytes=original_bytes, compressed_bytes=archive_path.stat().st_size,
                    compression=compression)
    finally:
        Path(temporary).unlink(missing_ok=True)


def restore_archive(archive_path, staging=None):
    # No tarfile extraction API is used: parent types are checked and links
    # are created last, so neither absolute links nor .. can redirect writes.
    with workspace_archive(archive_path) as archive:
        inventory = archive.getmembers()
        members = {m.name: m for m in inventory}
        if len(members) != len(inventory):
            raise RuntimeError("workspace archive inventory mismatch")
        descriptor = members.pop("manifest.json", None)
        if descriptor is None or not descriptor.isfile():
            raise RuntimeError("workspace archive is missing its manifest")
        with archive.extractfile(descriptor) as stream:
            manifest = json.load(stream)
        entries = manifest["entries"]
        if len(members) != len(entries):
            raise RuntimeError("workspace archive inventory mismatch")
        for member in members.values():
            if not member.name.startswith("payload/"):
                raise RuntimeError("unsafe workspace archive namespace")
            relative = member.name.removeprefix("payload/")
            name = PurePosixPath(relative)
            item = entries.get(relative)
            if name.is_absolute() or ".." in name.parts or not item or not relative or relative != str(name):
                raise RuntimeError("unsafe workspace archive path")
            for parent in name.parents:
                if str(parent) != "." and entries.get(str(parent), {}).get("kind") != "dir":
                    raise RuntimeError("workspace archive has a non-directory parent")
            expected = {"dir": member.isdir(), "file": member.isfile(), "link": member.issym()}
            if not expected[item["kind"]]:
                raise RuntimeError("workspace archive type mismatch")
            target = staging / name if staging else None
            if member.issym() and member.linkname != item["target"]:
                raise RuntimeError("workspace archive link mismatch")
            if member.isdir():
                if target:
                    target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                if member.size != item["identity"][3]:
                    raise RuntimeError("workspace archive size mismatch")
                with archive.extractfile(member) as incoming:
                    if target:
                        target.parent.mkdir(parents=True, exist_ok=True)
                        with target.open("xb") as out:
                            shutil.copyfileobj(incoming, out)
                        checksum = digest(target)
                    else:
                        checksum = hashlib.file_digest(incoming, "sha256").hexdigest()
                if checksum != item["sha256"]:
                    raise RuntimeError("workspace restored file checksum mismatch")
        if staging:
            # Restore children before changing parent permissions and timestamps.
            for name, item in sorted(entries.items(), key=lambda p: -p[0].count("/")):
                target = staging / name
                if item["kind"] == "link":
                    target.symlink_to(item["target"])
                else:
                    target.chmod(item["mode"])
                os.utime(target, ns=(item["mtime_ns"], item["mtime_ns"]), follow_symlinks=False)
        return manifest


def record_restore(workspace, manifest, content):
    """Bind verified regular files to their prior stat identities for Portage."""
    def fields(values):
        dev, ino, mode, size, mtime, ctime = values
        return ":".join(map(str, (dev, ino, mode, size, *divmod(mtime, 10**9),
                                  *divmod(ctime, 10**9))))

    fd, temporary = tempfile.mkstemp(prefix=".identities-", dir=workspace)
    try:
        with os.fdopen(fd, "w", encoding="ascii") as out:
            for name, entry in manifest["entries"].items():
                if entry["kind"] != "file":
                    continue
                before = entry["identity"]
                after = identity((content / name).lstat())
                if after[2:5] == before[2:5]:
                    out.write(f"{fields(after)} {fields(before)}\n")
        os.replace(temporary, workspace / "restore-identities")
    finally:
        Path(temporary).unlink(missing_ok=True)


def unpack(workspace, state):
    if not state.get("packed"):
        return
    compression = state.get("archive_format", "xz")
    if compression not in ARCHIVES:
        raise RuntimeError("unsupported workspace archive format")
    archive_path = workspace / ARCHIVES[compression]
    if digest(archive_path) != state["archive_sha256"]:
        raise RuntimeError("workspace archive checksum mismatch; expanded files were not replaced")
    staging = Path(tempfile.mkdtemp(prefix=".restore-", dir=workspace))
    try:
        manifest = restore_archive(archive_path, staging)
        content = workspace / "content"
        if content.exists():
            remove_owned(content, workspace)
        staging.rename(content)
        record_restore(workspace, manifest, content)
        state["packed"] = False
        atomic_json(workspace / "inputs.json", manifest["inputs"])
        state["last_used"] = time.time()
        state.pop("archive_sha256", None)
        state.pop("archive_format", None)
        atomic_json(workspace / "state.json", state)
        archive_path.unlink()
        detached = workspace / ".packed-content"
        if detached.exists():
            remove_owned(detached, workspace)
    finally:
        if staging.exists():
            remove_owned(staging, workspace)


def package_key(name):
    if not name or "\n" in name or "\r" in name:
        raise RuntimeError("workspace name must be nonempty and contain no newlines")
    return hashlib.sha256(name.encode()).hexdigest()[:24]


def package_base(root, name):
    base = root / package_key(name)
    base.mkdir(mode=0o700, parents=True, exist_ok=True)
    private_metadata_directory(base)
    return base


def index_for(base, name):
    path = base / "index.json"
    if path.exists():
        index = read_json(path)
        if index.get("schema") != SCHEMA or index.get("name") != name:
            raise RuntimeError("workspace identity/schema mismatch")
        return index
    if any(p.name != ".lock" for p in base.iterdir()):
        raise RuntimeError("refusing to adopt an unrecognised workspace directory")
    index = dict(schema=SCHEMA, name=name, profiles=[])
    atomic_json(path, index)
    return index


def configuration(base, context, out_of_tree):
    cache_path = base / "compilers.json"
    try:
        cache = read_json(cache_path)
    except (FileNotFoundError, ValueError):
        cache = {}
    compilers = {}
    changed = False
    for variable, default in (("CC", "clang"), ("CXX", "clang++")):
        words = shlex.split(os.environ.get(variable) or default)
        if not words or any(x in words for x in (";", "|", "&&")):
            raise RuntimeError(f"{variable} must name a literal compiler invocation")
        files = []
        for word in words:
            found = shutil.which(word)
            if found and not word.startswith("-"):
                path = Path(found).resolve()
                stamp = identity(path.lstat())
                previous = cache.get(str(path), {})
                if previous.get("identity") != stamp or not previous.get("sha256"):
                    cache[str(path)] = previous = dict(identity=stamp, sha256=digest(path))
                    changed = True
                files.append(dict(path=str(path), sha256=previous["sha256"]))
        if not files:
            raise RuntimeError(f"cannot identify {variable} compiler: {words[0]}")
        compilers[variable] = dict(arguments=words, files=files)
    if changed:
        atomic_json(cache_path, cache)
    return dict(environment={k: os.environ.get(k, "") for k in CONFIG_ENV},
                compilers=compilers, context=context, out_of_tree=out_of_tree)


def select_profile(base, index, context, out_of_tree, source):
    key = hashlib.sha256(encoded(context)).hexdigest()[:24]
    workspace = base / key
    if source is None and key not in index["profiles"]:
        raise RuntimeError("new workspace/configuration requires --source")
    if source is not None and not source.is_dir():
        raise RuntimeError("--source must be a prepared source directory")
    workspace.mkdir(mode=0o700, exist_ok=True)
    private_metadata_directory(workspace)
    path = workspace / "state.json"
    if path.exists():
        state = read_json(path)
        if state.get("schema") != SCHEMA or state.get("configuration") != context:
            raise RuntimeError("workspace profile configuration mismatch")
    else:
        if any(workspace.iterdir()):
            raise RuntimeError("refusing to adopt unrecognised build files")
        state = dict(schema=SCHEMA, configuration=context, out_of_tree=out_of_tree,
                     packed=False, last_used=time.time())
        atomic_json(path, state)
        (workspace / "content/source").mkdir(parents=True)
        (workspace / "content/build").mkdir()
    if source is None:
        require_synchronized(state)
        if not state.get("source"):
            raise RuntimeError("new workspace/configuration requires --source")
    selection = dict(current=key, out_of_tree=out_of_tree, context=context["context"]["user"])
    new_profile = key not in index["profiles"]
    # Explain the last switch using field names only. Compiler arguments,
    # environment values and dependency versions can contain private data.
    if key != index.get("current"):
        changed = []
        if index.get("current") in index["profiles"]:
            _, previous = read_profile(base, index["current"], readonly=True)
            before = previous["configuration"]
            changed = [name for name in CONFIG_ENV
                       if before["environment"].get(name) != context["environment"].get(name)]
            changed += [name for name in ("compilers", "out_of_tree", "context")
                        if before.get(name) != context.get(name)]
        state["selection"] = dict(new_profile=new_profile, changed=changed)
    if new_profile or not selection.items() <= index.items():
        index.update(selection)
        if new_profile:
            index["profiles"].append(key)
        return workspace, state, True
    return workspace, state, False


def read_profile(base, key, *, readonly=False):
    if not isinstance(key, str) or len(key) != 24 or any(c not in "0123456789abcdef" for c in key):
        raise RuntimeError("invalid profile")
    workspace = base / key
    private_metadata_directory(workspace, readonly=readonly)
    state = read_json(workspace / "state.json")
    if state.get("schema") != SCHEMA:
        raise RuntimeError("unsupported workspace schema")
    return workspace, state


def maintain(root, args):
    listing = args.action == "list"
    result, count = [], 0
    for marker in sorted(root.glob("*/index.json")):
        base = marker.parent
        if args.name and base.name != package_key(args.name):
            continue
        if base.is_symlink():
            raise RuntimeError("workspace index must not be a symlink")
        index = read_json(marker)
        if index.get("schema") != SCHEMA or package_key(index["name"]) != base.name:
            raise RuntimeError("workspace identity/schema mismatch")
        if args.name and index["name"] != args.name:
            continue
        private_metadata_directory(base, readonly=listing)
        try:
            with nullcontext() if listing else locked(base / ".lock", nonblocking=True):
                for key in index["profiles"]:
                    workspace, state = read_profile(base, key, readonly=listing)
                    if listing:
                        result.append(dict(name=index["name"], profile=key, profile_id=key, current=key == index.get("current"),
                                           packed=state.get("packed", False), last_used=state.get("last_used")))
                    elif not state.get("packed") and time.time() - state["last_used"] >= args.idle_seconds:
                        try:
                            pack(workspace, state, args.compression)
                            count += 1
                        except WorkspaceBusy:
                            pass
        except BlockingIOError:
            if listing:
                raise
    return result if listing else dict(packed_workspaces=count)


def allocation(directory):
    """Regular-file bytes. Count hard-linked storage once per tree."""
    logical, blocks, seen = 0, 0, set()
    for parent, _, files in os.walk(directory, onerror=raise_walk_error):
        for name in files:
            info = (Path(parent) / name).lstat()
            if stat.S_ISREG(info.st_mode):
                logical += info.st_size
                key = info.st_dev, info.st_ino
                if key not in seen:
                    seen.add(key)
                    blocks += info.st_blocks * 512
    return logical, blocks


def raise_walk_error(error):
    raise error


def storage_row(base, index, key, now, idle):
    directory, state = read_profile(base, key, readonly=True)
    size, allocated = allocation(directory)
    stamp = [identity((directory / "state.json").lstat())]
    packed = state.get("packed", False)
    if type(packed) is not bool or not math.isfinite(state["last_used"]):
        raise RuntimeError("invalid profile storage state")
    archive_bytes = 0
    current = key == index.get("current")
    protected = []
    if current:
        protected.append("current")
    if state.get("sync_pending"):
        protected.append("sync_pending")
    if state.get("owner") and owner_busy(state["owner"]):
        protected.append("active_lease")
    if now - state["last_used"] < idle:
        protected.append("young")
    if packed:
        archive = directory / ARCHIVES[state.get("archive_format", "xz")]
        if not stat.S_ISREG(archive.lstat().st_mode):
            raise RuntimeError("invalid workspace archive")
        stamp.append(identity(archive.lstat()))
        archive_bytes = stamp[-1][3]
        # An interrupted pack or an unexpected user file needs investigation.
        content = directory / "content"
        source = content / "source"
        if not (set(directory.iterdir()) == {archive, directory / "state.json", content}
                and not content.is_symlink() and set(content.iterdir()) == {source}
                and not source.is_symlink() and source.is_dir() and not any(source.iterdir())):
            protected.append("unexpected_content")
    else:
        protected.append("expanded")
    return dict(name=index["name"], profile=key, current=current, packed=packed,
                inventory=hashlib.sha256(encoded(stamp)).hexdigest(),
                bytes=size, allocated_bytes=allocated, archive_bytes=archive_bytes,
                last_used=state["last_used"], protected=protected,
                saved_bytes=state.get("original_bytes", archive_bytes) - archive_bytes if packed else 0,
                last_sync=state.get("last_sync"), selection=state.get("selection"),
                last_build=state.get("last_build"), packable=protected == ["expanded"],
                eligible=not protected)


def storage(root, args):
    """Hold all selected package locks until a reviewed application completes."""
    now = time.time()
    rows, busy = [], []
    with ExitStack() as locks:
        for marker in sorted(root.glob("*/index.json")):
            base = marker.parent
            if args.name and base.name != package_key(args.name):
                continue
            private_metadata_directory(base, readonly=True)
            lock = base / ".lock"
            if not stat.S_ISREG(lock.lstat().st_mode):
                raise RuntimeError("invalid workspace lock")
            try:
                # An inventory may span many packages. Retain locks only for
                # an apply, where deleting on a changed selection is unsafe.
                with ExitStack() as local:
                    (locks if args.apply else local).enter_context(locked(lock, nonblocking=True, create=False))
                    index = read_json(marker)
                    if index.get("schema") != SCHEMA or package_key(index["name"]) != base.name:
                        raise RuntimeError("workspace identity/schema mismatch")
                    profiles = index["profiles"]
                    if (not isinstance(profiles, list) or len(profiles) != len(set(profiles)) or
                            (profiles and index.get("current") not in profiles)):
                        raise RuntimeError("invalid workspace profile list")
                    rows.extend(storage_row(base, index, key, now, args.idle_seconds)
                                for key in index["profiles"])
            except BlockingIOError:
                busy.append(base.name)
        total = sum(row["bytes"] for row in rows)
        reclaimable = sum(row["bytes"] for row in rows if row["eligible"])
        reasons = {}
        for row in rows:
            for reason in row["protected"]:
                group = reasons.setdefault(reason, dict(count=0, bytes=0))
                group["count"] += 1
                group["bytes"] += row["bytes"]
        if busy:
            reasons["locked_packages"] = dict(count=len(busy), bytes=None)
        result = dict(profiles=rows, bytes=total, busy_packages=busy, protected=reasons,
                      allocated_bytes=sum(row["allocated_bytes"] for row in rows),
                      eligible_bytes=reclaimable, minimum_bytes=None if busy else total - reclaimable)
        if args.action == "storage":
            return result
        remaining, selected = total, []
        for row in sorted(rows, key=lambda item: (item["last_used"], item["profile"])):
            if remaining <= args.max_bytes:
                break
            if row["eligible"]:
                selected.append({k: row[k] for k in ("name", "profile", "bytes", "allocated_bytes")})
                remaining -= row["bytes"]
        review = hashlib.sha256(encoded([str(root), args.name, args.idle_seconds, args.max_bytes,
                                         result, selected])).hexdigest()
        if args.apply:
            if args.review_id and args.review_id != review:
                raise RuntimeError("cleanup plan changed since review, preview it again")
            for row in selected:
                base = root / package_key(row["name"])
                key = row["profile"]
                index = index_for(base, row["name"])
                directory, state = read_profile(base, key, readonly=True)
                check_owner(state)
                if key == index.get("current") or not state.get("packed") or state.get("sync_pending"):
                    raise RuntimeError("workspace selection changed during cleanup")
                # Unpublish first so an interruption cannot leave the index
                # referring to an archive that no longer exists.
                index["profiles"].remove(key)
                atomic_json(base / "index.json", index)
                remove_owned(directory, base)
        result.update(apply=args.apply, selected=selected, skipped=[], review_id=review,
                      bytes_before=total, bytes_after=remaining, limit_bytes=args.max_bytes,
                      selected_allocated_bytes=sum(row["allocated_bytes"] for row in selected),
                      within_limit=remaining <= args.max_bytes and not busy)
        return result


def paths(workspace, state):
    source = workspace / "content/source"
    return source, workspace / "content/build" if state["out_of_tree"] else source


def run_child(command, cwd, env):
    process = None
    interrupted = 0

    def forward(sig, frame):
        nonlocal interrupted
        interrupted = sig
        if process is not None and process.poll() is None:
            try:
                os.killpg(process.pid, sig)
            except ProcessLookupError:
                pass

    previous = {s: signal.signal(s, forward) for s in
                (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT, signal.SIGTERM)}
    try:
        try:
            process = subprocess.Popen(command, cwd=cwd, env=env, start_new_session=True)
        except FileNotFoundError as exc:
            raise RuntimeError(f"cannot start {command[0]!r}. After -- supply a full command "
                               "such as -- omktr --ninja -j2 all") from exc
        if interrupted:
            forward(interrupted, None)
        code = process.wait()
        code = 128 + interrupted if interrupted else 128 - code if code < 0 else code
        if code:
            raise WorkspaceCommandError(code)
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def executable():
    tool = os.environ.get("OMKTR_WORKSPACE_TOOL") or shutil.which("omktr")
    if not tool:
        raise RuntimeError("cannot locate the Openmktr executable")
    return Path(tool).resolve(strict=True)


DRIVER = re.compile(r"(?:[A-Za-z0-9_.+-]+-)?(?:clang(?:\+\+)?|gcc|g\+\+|cc|c\+\+)(?:-[0-9.]+)?$")


def driver(words):
    for i, word in enumerate(words):
        program = Path(word).name
        if program in ("env", "ccache", "sccache", "distcc") or "=" in word:
            continue
        return i if DRIVER.fullmatch(program) else None
    return None


def job_limits():
    available = (len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity")
                 else getattr(os, "process_cpu_count", os.cpu_count)())
    jobs = dict(affinity=available, quota_cpus=None, jobserver=False, requested=None)
    try:
        quota, period = Path("/sys/fs/cgroup/cpu.max").read_text().split()
        if quota != "max":
            jobs["quota_cpus"] = math.ceil(int(quota) / int(period))
    except (OSError, ValueError, ZeroDivisionError):
        pass
    flags = os.environ.get("MAKEFLAGS", "")
    jobs["jobserver"] = bool(os.environ.get("KATI_JOBSERVER_FIFO") or
                             "--jobserver-auth=" in flags or "--jobserver-fds=" in flags)
    match = re.search(r"(?:^|\s)(?:-?[a-zA-Z]*j\s*|--jobs(?:=|\s+))(\d+)(?:\s|$)", flags)
    if match:
        jobs["requested"] = int(match[1])
    return jobs


def limit_jobs(command, per_job, limit=None):
    """Never replace a parent jobserver or a user-supplied -j policy."""
    jobs = job_limits()
    if (len(command) < 2 or command[1] != "--ninja" or
            Path(shutil.which(str(command[0])) or command[0]).resolve() != executable()):
        raise RuntimeError("--memory-per-job requires an omktr --ninja invocation")
    jobs.update(per_job_bytes=per_job, applied=False)
    if jobs["jobserver"]:
        jobs["reason"] = "inherited jobserver"
        return command, jobs
    if (jobs["requested"] is not None or os.environ.get("KATI_JOBS") or
            re.search(r"(?:^|\s)(?:-?[a-zA-Z]*j|--jobs)(?:\s|$)", os.environ.get("MAKEFLAGS", "")) or
            any(arg.startswith("-") and not re.fullmatch(r"-l[0-9.]+", arg) for arg in command[2:])):
        jobs["reason"] = "existing job policy or custom options"
        return command, jobs
    caps = [limit] if limit else []
    try:
        ceiling = int(Path("/sys/fs/cgroup/memory.max").read_text().strip())
        current = int(Path("/sys/fs/cgroup/memory.current").read_text().strip())
        caps.append(max(0, ceiling - current))
    except (OSError, ValueError):
        pass
    if not caps:
        raise RuntimeError("no finite cgroup memory cap, specify --memory-budget in bytes")
    count = max(1, min(min(caps) // per_job, jobs["affinity"] or 1, jobs["quota_cpus"] or jobs["affinity"] or 1))
    jobs.update(available_bytes=min(caps), applied=True, jobs=count,
                reason="insufficient for one job, serialized" if min(caps) < per_job else "estimated memory and CPU limits")
    return [*command[:2], f"-j{count}", *command[2:]], jobs


def diagnose(mode):
    tool = executable()
    version = json.loads(subprocess.check_output([tool, "--version-json"], timeout=10))
    compilers = {}
    for name, fallback in (("CC", "clang"), ("CXX", "clang++")):
        words = shlex.split(os.environ.get(name) or fallback)
        index = driver(words)
        compilers[name] = dict(command=words[0] if words else None, recognized=index is not None,
                               path=shutil.which(words[0]) if words else None,
                               driver=shutil.which(words[index]) if index is not None else None)
    path_tool = shutil.which("omktr")
    ninja = shutil.which("ninja")
    return dict(schema=1, mode=mode, binary=str(tool), version=version, helper=str(Path(__file__).resolve()),
                path_binary=path_tool, shadowed=bool(path_tool and Path(path_tool).resolve() != tool),
                ninja=ninja, ninja_required=mode != "direct", python=sys.executable,
                python_version=sys.version.split()[0], jobs=job_limits(), compilers=compilers)


def explain(root, goals, env=None):
    result = subprocess.run([executable(), "--why", "--json", *goals], cwd=root,
                            env=env, capture_output=True, timeout=120)
    if result.returncode:
        raise RuntimeError("cannot inspect this graph, run omktr --why to see the diagnostic")
    return json.loads(result.stdout)["targets"], len(result.stdout)


def graph_shape(targets):
    """Count distinct edges and compute longest paths without using the call stack."""
    edges = {}
    for row in targets:
        deps = edges.setdefault(row["target"], set())
        deps.update(row["prerequisites"])
        deps.update(row["order_only"])
    owners = {}
    for target, inputs in edges.items():
        for dep in inputs:
            owners.setdefault(dep, []).append(target)
    pending = {name: len(inputs) for name, inputs in edges.items()}
    ready = [name for name in pending.keys() | owners.keys() if not pending.get(name)]
    widths = []
    while ready:
        widths.append(len(ready))
        upcoming = []
        for node in ready:
            for consumer in owners.get(node, ()):
                pending[consumer] -= 1
                if not pending[consumer]:
                    upcoming.append(consumer)
        ready = upcoming
    unresolved = sum(1 for count in pending.values() if count)
    return dict(nodes=sum(widths) + unresolved, edges=sum(map(len, edges.values())),
                depth=len(widths) if not unresolved else None, width=max(widths, default=0),
                unresolved=unresolved)


def graph_report(root, goals):
    import resource
    targets, size = explain(root, goals)
    shape = graph_shape(targets)
    stack = resource.getrlimit(resource.RLIMIT_STACK)[0]
    graph = root / ".openmktr/ninja/build.ninja"
    return dict(schema=1, **shape, stack_bytes=None if stack == resource.RLIM_INFINITY else stack,
                serialized_json_bytes=size, existing_ninja_bytes=graph.stat().st_size if graph.is_file() else None,
                scope="resolved Make graph for requested goals, excluding runtime submakes")


def command_kind(commands):
    """Use simple syntax only to recognize links. Compiles come from --compdb."""
    if len(commands) != 1 or any(c in commands[0] for c in ";&|<>`$#\r\n"):
        return "other"
    try:
        words = shlex.split(commands[0])
    except ValueError:
        return "other"
    if not words or "-o" not in words:
        return "other"
    if driver(words) is not None:
        if not {"-c", "-S", "-E", "-M", "-MM"}.intersection(words):
            return "link"
    if Path(words[0]).name in ("ld", "ld.lld", "lld"):
        return "link"
    return "other"


def read_log(build):
    log = build / ".openmktr/ninja/.ninja_log"
    if not log.is_file():
        return b""
    data = log.read_bytes()
    if not data.startswith(b"# ninja log v"):
        raise RuntimeError("unsupported Ninja log")
    return data[data.find(b"\n") + 1:]


def scheduler_delay(targets, intervals):
    """Infer elapsed time between last known input completion and action start.

    Sum over logged outputs, not wall time. Unknown dependencies (including a
    submake or a generated depfile) can add other waits, so this cannot isolate
    the cost of a memory cap. Subtract the initial launch delay for root jobs.
    """
    first = min((start for start, _ in intervals.values()), default=0)
    delay = 0
    for row in targets:
        name = os.path.normpath(row["target"])
        if name not in intervals:
            continue
        deps = row["prerequisites"] + row["order_only"]
        ready = max((intervals.get(os.path.normpath(n), (0, first))[1] for n in deps), default=first)
        delay += max(0, intervals[name][0] - ready)
    return delay


def measure_build(command, build, env, stats):
    # Restrict inspection to plain managed invocations. Replaying arbitrary
    # command options could enter another tree, touch outputs or run a subtool.
    if (len(command) < 2 or command[1] != "--ninja" or
            Path(shutil.which(str(command[0])) or command[0]).resolve() != executable() or
            any(arg.startswith("-") and not re.fullmatch(r"-j[0-9]+", arg) for arg in command[2:])):
        raise RuntimeError("--measure requires a managed build with ordinary goals and optional -jN")
    before = read_log(build)
    # Ninja can schedule a timestamp guard without invoking the compiler.
    # Verify that an output actually changed before counting a logged action.
    original = {}
    for folder, directories, files in os.walk(build, onerror=raise_walk_error):
        if ".openmktr" in directories:
            directories.remove(".openmktr")
        for name in files:
            path = Path(folder) / name
            original[path] = identity(path.lstat())
    start = time.monotonic_ns()
    run_child(command, build, env)
    stats["elapsed_ns"] = time.monotonic_ns() - start
    try:
        after = read_log(build)
        if not after.startswith(before):
            raise RuntimeError("Ninja log compacted")
        targets, _ = explain(build, command[2:], env)
        kinds = {os.path.normpath(row["target"]): command_kind(row["commands"])
                 for row in targets if row["commands"]}
        database = subprocess.run([executable(), "--compdb=-", *command[2:]], cwd=build, env=env,
                                  capture_output=True, check=True, timeout=120)
        for row in json.loads(database.stdout):
            output = Path(row["directory"]) / row["output"]
            kinds[os.path.relpath(output, build)] = "compile"
        changed = dict(compile=0, link=0, other=0)
        uncertain = 0
        intervals = {}
        for line in after[len(before):].splitlines():
            started, finished, _, output, _ = line.split(b"\t")
            name = os.path.normpath(os.fsdecode(output))
            intervals[name] = (int(started), int(finished))
            path = build / name
            if not path.is_relative_to(build) or not path.is_file() or original.get(path) == identity(path.lstat()):
                uncertain += 1
            else:
                changed[kinds.get(name, "other")] += 1
        stats.update(work=changed, uncertain_outputs=uncertain,
                     estimated_ready_wait_ms=scheduler_delay(targets, intervals),
                     recognized_targets={k: list(kinds.values()).count(k) for k in changed},
                     scope="changed outputs of logged top-level Ninja commands")
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError):
        # The executed build has succeeded. A partial measurement cannot
        # safely be reported as zero work or turn success into failure.
        stats["measurement_error"] = "cannot reconcile Ninja log and resolved commands"

def graph_hash(data):
    """Match GraphDigest in src/graph_optimization.cc."""
    checksum = 14695981039346656037
    for byte in data:
        checksum = ((checksum ^ byte) * 1099511628211) & 0xffffffffffffffff
    return str(checksum)


def checked_pack(path):
    """Recognize only the engine's sealed, single-link immutable recipe packs."""
    st = path.lstat()
    if (not stat.S_ISREG(st.st_mode) or st.st_nlink != 1 or st.st_uid != os.geteuid()
            or stat.S_IMODE(st.st_mode) != 0o400 or st.st_size > 1024 * 1024):
        return False
    with metadata_file(path) as stream:
        data = stream.read(1024 * 1024 + 1)
    if not data.startswith(b"OMKTR_RECIPE1\n"):
        return False
    return path.name.split(".")[1] == f"pack-{graph_hash(data)}"


def graph_fields(data):
    """Length-prefixed strings from AppendGraphString. Never accept a short frame."""
    pos = 0
    while pos < len(data):
        size = int.from_bytes(data[pos:pos + 8], "little")
        pos += 8
        if pos + size > len(data):
            raise RuntimeError("truncated generation manifest")
        yield data[pos:pos + size]
        pos += size


def checked_generation(generation, info):
    # Only ordinary v1 generations have a single self-contained graph.
    # A truncated/replaced graph could otherwise make a live pack look stale.
    with metadata_file(generation / "manifest") as stream:
        if os.fstat(stream.fileno()).st_size > 256 * 1024:
            raise RuntimeError("unexpected generation manifest size")
        outer = list(graph_fields(stream.read(256 * 1024)))
    if len(outer) != 3 or outer[0] != b"OMKTR_GRAPH1" or graph_hash(outer[2]).encode() != outer[1]:
        raise RuntimeError("unverified generation manifest")
    fields = list(graph_fields(outer[2]))
    signature = [info.st_dev, info.st_ino, info.st_mode, info.st_size,
                 *divmod(info.st_mtime_ns, 10**9), *divmod(info.st_ctime_ns, 10**9)]
    if fields[:3] != [b"generation-v1", b"build.ninja", ":".join(map(str, signature)).encode()]:
        raise RuntimeError("generation identity changed or unsupported")


def recipe_plan(directory, generation_root):
    """Mark descriptors used by *all* retained generations, including active readers."""
    record = re.compile(rb"[a-f0-9]{1,16}(?:\.\d+)?\.packed-\d+(?:\.\d+)?")
    referenced = set()
    generations = []
    for generation in sorted(generation_root.glob("g-*")):
        private_metadata_directory(generation, readonly=True)
        generations.append(generation.name)
        files = {p.name for p in generation.iterdir()}
        if (not {"manifest", ".lease", "build.ninja", "ninja.sh"} <= files or
                files - {"manifest", ".lease", "build.ninja", "env.sh", ".kati_stamp",
                         ".kati_stamp.includes", ".kati_stamp.vpath",
                         "ninja.sh", "ninja.sh.launch"}):
            raise RuntimeError("only complete ordinary Ninja generations support recipe collection")
        for name in files:
            path = generation / name
            if not stat.S_ISREG(path.lstat().st_mode):
                raise RuntimeError("unexpected generation entry")
            if name == "build.ninja":
                # Keep a chunk overlap for descriptors crossing the read boundary.
                with metadata_file(path) as stream:
                    info = os.fstat(stream.fileno())
                    checked_generation(generation, info)
                    tail = b""
                    remaining = info.st_size
                    while remaining:
                        chunk = stream.read(min(remaining, 1024 * 1024))
                        if not chunk:
                            raise RuntimeError("truncated generation graph")
                        remaining -= len(chunk)
                        data = tail + chunk
                        referenced.update(os.fsdecode(m) for m in record.findall(data))
                        tail = data[-128:]
                    if identity(info) != identity(path.lstat()):
                        raise RuntimeError("generation changed during inventory")
    if not generations or os.readlink(generation_root / "current") not in generations:
        raise RuntimeError("cannot establish the active generation")
    packs = {}
    links = {}
    for path in sorted(directory.iterdir()):
        if record.fullmatch(os.fsencode(path.name)) and path.is_symlink():
            ref = re.fullmatch(r"omktr-p1:(\.pack-\d+(?:\.\d+)?):\d+:\d+", os.readlink(path))
            if not ref:
                raise RuntimeError("invalid recipe descriptor")
            links[path.name] = ref[1]
        elif re.fullmatch(r"\.pack-\d+(?:\.\d+)?", path.name):
            if checked_pack(path):
                packs[path.name] = identity(path.lstat())
        elif path.is_symlink():
            raise RuntimeError("unexpected recipe link")
    live = {pack for link, pack in links.items() if link in referenced}
    unused = sorted(packs.keys() - live)
    stale = sorted(link for link, pack in links.items() if link not in referenced and pack in packs)
    return dict(generations=generations, live_descriptors=len(links.keys() & referenced),
                live_packs=len(live), descriptors=len(links), candidate_packs=unused,
                candidate_descriptors=stale, candidate_bytes=sum(packs[name][3] for name in unused),
                review_id=hashlib.sha256(encoded([str(directory), generations, packs, links, unused, stale])).hexdigest())


def tree_storage(root, args):
    """Inventory a normal local managed graph. Never remove success records."""
    graph = root / ".openmktr/ninja"
    result = dict(bytes=0, allocated_bytes=0, recipes=[], collected=False)
    if not graph.exists():
        if args.collect_review:
            raise RuntimeError("no managed tree to collect")
        return result
    if graph.is_symlink() or not graph.is_dir():
        raise RuntimeError("invalid managed directory")
    result["bytes"], result["allocated_bytes"] = allocation(graph)
    for path in sorted(graph.iterdir()):
        if path.name.startswith((".kati_recipes", ".recipes")) and not path.is_symlink() and path.is_dir():
            logical, allocated = allocation(path)
            result["recipes"].append(dict(name=path.name, bytes=logical, allocated_bytes=allocated))
    if not result["recipes"]:
        if args.collect_review:
            raise RuntimeError("no eligible recipe directory")
        return result
    directory = graph / result["recipes"][0]["name"]
    try:
        # The managed command serializes builds with a POSIX record lock.
        # The generation writer uses flock. Never wait on either lock.
        with ExitStack() as stack:
            for path in (graph, directory, graph / ".omktr-generations"):
                private_metadata_directory(path, readonly=True)
            lock = root / ".openmktr/build.lock"
            if not stat.S_ISREG(lock.lstat().st_mode):
                raise RuntimeError("unknown build lock")
            fcntl.lockf(stack.enter_context(metadata_file(lock, writable=True)), fcntl.LOCK_EX | fcntl.LOCK_NB)
            groups = list((graph / ".omktr-generations").iterdir())
            if len(groups) != 1 or directory.name not in (".kati_recipes", ".recipes") or len(result["recipes"]) != 1:
                raise RuntimeError("collection requires a single default graph")
            group = groups[0]
            private_metadata_directory(group, readonly=True)
            writer = group / ".writer"
            if not stat.S_ISREG(writer.lstat().st_mode):
                raise RuntimeError("unknown generation lock")
            fcntl.flock(stack.enter_context(metadata_file(writer)), fcntl.LOCK_EX | fcntl.LOCK_NB)
            if os.readlink(graph / "build.ninja") != str(group / "current/build.ninja"):
                raise RuntimeError("not the managed graph alias")
            plan = recipe_plan(directory, group)
            result["collection"] = plan
            if args.collect_review is not None:
                if args.collect_review != plan["review_id"]:
                    raise RuntimeError("recipe inventory changed since review")
                # Interruption can leave only unreferenced packs. The next
                # preview rediscovers them without a journal or eager unlink.
                for name in plan["candidate_descriptors"] + plan["candidate_packs"]:
                    (directory / name).unlink()
                result["collected"] = True
    except (OSError, RuntimeError) as error:
        if args.collect_review is not None:
            raise
        result["collection_unavailable"] = str(error)
    return result



def portage_context():
    required = ("CATEGORY", "PN", "SLOT", "CHOST", "S", "WORKDIR", "PORTAGE_BUILDDIR")
    if any(not os.environ.get(k) for k in required):
        raise RuntimeError("Portage workspace requires a native EAPI 8 source build")
    if os.environ.get("EAPI") != "8" or os.environ.get("EPREFIX", ""):
        raise RuntimeError("Portage workspace currently supports EAPI 8 without Prefix")
    if os.environ.get("CBUILD", os.environ["CHOST"]) != os.environ["CHOST"]:
        raise RuntimeError("Portage workspace currently supports native builds")
    owner = str(portage_lock(os.environ["PORTAGE_BUILDDIR"]))
    if not owner_busy(owner):
        raise RuntimeError("Portage build-directory lock is not held")
    name = "/".join((os.environ["CATEGORY"], os.environ["PN"])) + ":" + os.environ["SLOT"] + ":" + os.environ["CHOST"]
    # Installed dependency identities isolate ABI/configuration changes without
    # keying the workspace on the package's own PV/PVR/PF or WORKDIR pathname.
    dependencies = {}
    expressions = {k: os.environ.get(k, "") for k in ("DEPEND", "BDEPEND")}
    if any(expressions.values()):
        import portage
        db = portage.db[portage.root]["vartree"].dbapi
        for expression in expressions.values():
            atoms = portage.dep.use_reduce(expression, uselist=os.environ.get("USE", "").split(),
                                           flat=True, token_class=portage.dep.Atom)
            for atom in atoms:
                if isinstance(atom, portage.dep.Atom) and not atom.blocker:
                    for cpv in db.match(atom):
                        dependencies[cpv] = db.aux_get(cpv, ["SLOT", "USE", "COUNTER"])
    return name, owner, dependencies


def main():
    if sys.version_info < (3, 14):
        raise RuntimeError("workspace commands require Python 3.14 or newer")
    run_help = sys.argv[1:2] == ["run"]
    parser = argparse.ArgumentParser(
        prog="omktr --workspace", formatter_class=argparse.RawDescriptionHelpFormatter,
        usage="%(prog)s run --name NAME [--source DIR] [OPTIONS] [-- COMMAND [ARG ...]]" if run_help else None,
        description=("Run omktr --ninja in a retained workspace. Supply --source for a new configuration. "
                     "After -- give a complete command including its executable." if run_help else __doc__),
        epilog="omktr --workspace run --name demo --source ./project -- omktr --ninja -j2 all")
    def other_action(text=None):
        return argparse.SUPPRESS if run_help else text

    parser.add_argument("action", choices=("run", "path", "status", "pack", "unpack", "gc", "list",
                                           "storage", "prune", "diagnose", "graph", "tree-storage",
                                           "portage-prepare", "portage-enter"), help=other_action())
    parser.add_argument("--root", type=Path, default=Path(os.environ.get("OMKTR_WORKSPACE_ROOT",
                        str(Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "openmktr/workspaces"))))
    parser.add_argument("--name")
    parser.add_argument("--profile", help=other_action("profile_id from list or status"))
    parser.add_argument("--source", type=Path)
    parser.add_argument("--context")
    parser.add_argument("--measure", action="store_true", help="measure logged work in a managed workspace run")
    parser.add_argument("--memory-per-job", type=int, help="opt in to a managed build job estimate using bytes per job")
    parser.add_argument("--memory-budget", type=int, help="maximum bytes available for the job estimate")
    parser.add_argument("--mode", choices=("direct", "managed", "standalone"), help=other_action("diagnose the selected mode"))
    layout = parser.add_mutually_exclusive_group()
    layout.add_argument("--out-of-tree", dest="out_of_tree", action="store_true", default=None)
    layout.add_argument("--in-source", dest="out_of_tree", action="store_false")
    parser.add_argument("--configure", help="explicit POSIX shell command; workspace paths are exported")
    parser.add_argument("--review-id", help=other_action("abort --apply if this preview fingerprint has changed"))
    parser.add_argument("--collect-review", help=other_action("collect unreferenced ordinary recipe packs from a tree-storage preview"))
    parser.add_argument("--max-bytes", type=int, help=other_action("prune budget for logical profile bytes"))
    parser.add_argument("--apply", action="store_true", help=other_action("delete the selected idle, packed, noncurrent profiles"))
    parser.add_argument("--idle-seconds", type=float, default=3600, help=other_action())
    parser.add_argument("--compression", choices=tuple(ARCHIVES), default=None,
                        help=other_action(f"packing format for pack/gc (default: {DEFAULT_COMPRESSION})"))
    # REMAINDER is split explicitly so workspace options remain ordinary options.
    arguments = sys.argv[1:]
    command = []
    if "--" in arguments:
        split = arguments.index("--")
        arguments, command = arguments[:split], arguments[split + 1:]
    args = parser.parse_args(arguments)
    if args.collect_review is not None and (args.action != "tree-storage" or not re.fullmatch(r"[0-9a-f]{64}", args.collect_review)):
        parser.error("--collect-review needs a tree-storage preview ID")
    if args.measure and args.action != "run":
        parser.error("--measure requires run")
    if args.memory_budget is not None and (args.memory_budget < 1 or not args.memory_per_job):
        parser.error("a positive --memory-budget requires --memory-per-job")
    if args.memory_per_job is not None and (args.memory_per_job < 1 or args.action != "run"):
        parser.error("--memory-per-job requires run and a positive number of bytes")
    if args.mode is not None and args.action != "diagnose":
        parser.error("--mode requires diagnose")
    if args.action in ("diagnose", "graph", "tree-storage"):
        if args.apply or args.max_bytes is not None or args.review_id:
            parser.error("storage maintenance options require prune")
        directory = (args.source or Path.cwd()).resolve(strict=True)
        if args.action == "diagnose":
            report = diagnose(args.mode or "direct")
            print(json.dumps(report, indent=2))
            if report["ninja_required"] and not report["ninja"]:
                raise RuntimeError("Ninja 1.13.2+ is required. Check ninja --version or use Direct mode.")
        elif args.action == "graph":
            if any(arg.startswith("-") for arg in command):
                parser.error("only goal names are supported after --")
            print(json.dumps(graph_report(directory, command), indent=2))
        else:
            print(json.dumps(tree_storage(directory, args), indent=2))
        return
    if not math.isfinite(args.idle_seconds) or args.idle_seconds < 0:
        parser.error("--idle-seconds must be finite and nonnegative")
    if args.review_id is not None and (not args.apply or len(args.review_id) != 64):
        parser.error("--review-id requires --apply and a preview fingerprint")
    if args.action == "prune":
        if args.max_bytes is None or args.max_bytes < 0:
            parser.error("prune requires nonnegative --max-bytes")
    elif args.apply or args.max_bytes is not None:
        parser.error("--apply and --max-bytes require prune")
    if args.compression is not None and args.action not in ("pack", "gc"):
        parser.error("--compression applies only to pack and gc")
    args.compression = args.compression or DEFAULT_COMPRESSION
    root = args.root.resolve()
    if args.profile and args.action not in ("status", "pack", "unpack"):
        parser.error("--profile applies only to status, pack and unpack")
    if args.action in ("storage", "prune") and not root.exists():
        print(json.dumps(storage(root, args)))
        return
    if args.action == "list" and not root.exists():
        print("[]")
        return
    root.mkdir(parents=True, exist_ok=True)
    cache_owner = root.stat()
    if os.geteuid() == 0 and cache_owner.st_uid != 0:
        if args.action in ("run", "portage-prepare"):
            raise RuntimeError("run builds as the workspace cache owner")
        # Maintenance must not turn a build user's cached data into root-owned
        # files, or extract user-controlled data with root privileges.
        os.setgroups([])
        os.setgid(cache_owner.st_gid)
        os.setuid(cache_owner.st_uid)
    elif cache_owner.st_uid != os.geteuid():
        raise RuntimeError("workspace cache must belong to the current build user")
    if stat.S_IMODE(cache_owner.st_mode) & 0o022:
        raise RuntimeError("workspace cache must not be writable by other users")
    if args.action in ("storage", "prune"):
        print(json.dumps(storage(root, args)))
        return
    if args.action in ("list", "gc"):
        print(json.dumps(maintain(root, args)))
        return
    owner, dependencies = None, {}
    if args.action.startswith("portage-"):
        args.name, owner, dependencies = portage_context()
    if not args.name:
        parser.error("--name is required")
    base = package_base(root, args.name)
    with locked(base / ".lock"):
        index = index_for(base, args.name)
        if args.action in ("run", "portage-prepare"):
            if args.context is None:
                args.context = index.get("context", "")
            if args.action == "portage-prepare":
                args.source = Path(os.environ["S"])
                original_build = Path(os.environ.get("B") or os.environ["S"])
                args.out_of_tree = original_build.resolve() != args.source.resolve()
                if (not args.source.resolve().is_relative_to(Path(os.environ["WORKDIR"]).resolve()) or
                        not original_build.resolve().is_relative_to(Path(os.environ["WORKDIR"]).resolve())):
                    raise RuntimeError("Portage source/build directories must be inside WORKDIR")
            if args.out_of_tree is None:
                args.out_of_tree = index.get("out_of_tree", False)
            context = configuration(base, dict(user=args.context, dependencies=dependencies), args.out_of_tree)
            previous = index.get("current")
            workspace, state, changed = select_profile(
                base, index, context, args.out_of_tree, args.source)
            check_owner(state, owner)
            unpack(workspace, state)
            if args.source:
                sync_start = time.monotonic_ns()
                recovering = bool(state.get("sync_pending"))
                if recovering:
                    state.pop("configured", None)
                state["sync_pending"] = str(args.source.resolve())
                atomic_json(workspace / "state.json", state)
                with synchronization_staging(workspace):
                    synchronize(args.source, workspace / "content/source", state, workspace, force=recovering)
                sync_ns = time.monotonic_ns() - sync_start
                state.pop("sync_pending", None)
            state.update(owner=owner, last_used=time.time())
            atomic_json(workspace / "state.json", state)
            # Keep the previous selection until the candidate is usable.
            if changed:
                atomic_json(base / "index.json", index)
            source, build = paths(workspace, state)
            if owner:
                print(str(source) + "\n" + str(build))
                return
            env = dict(os.environ, OMKTR_WORKSPACE_SOURCE=str(source), OMKTR_WORKSPACE_BUILD=str(build))
            configure = args.configure if args.configure is not None else state.get("configure")
            stats = dict(succeeded=False, measured=args.measure, switched=workspace.name != previous,
                         synchronization_ns=sync_ns if args.source else None)
            try:
                if args.configure is not None:
                    state["configure"] = configure
                    if not configure:
                        state.pop("configured", None)
                if configure:
                    signature = hashlib.sha256(encoded([configure, state["source_digest"]])).hexdigest()
                    if state.get("configured") != signature:
                        # A failed replacement may have modified configuration
                        # outputs. Never bless the older successful signature,
                        # or forget the command that must be retried next time.
                        state.pop("configured", None)
                        started = time.monotonic_ns()
                        run_child(["/bin/sh", "-c", configure], build, env)
                        stats["configure_ns"] = time.monotonic_ns() - started
                        state.update(configure=configure, configured=signature)
                tool = os.environ.get("OMKTR_WORKSPACE_TOOL") or shutil.which("omktr")
                if not command and not tool:
                    raise RuntimeError("cannot locate omktr; supply an explicit command after --")
                command = command or [tool, "--ninja"]
                if args.memory_per_job:
                    command, stats["job_policy"] = limit_jobs(command, args.memory_per_job, args.memory_budget)
                if args.measure:
                    measure_build(command, build, env, stats)
                else:
                    started = time.monotonic_ns()
                    run_child(command, build, env)
                    stats["elapsed_ns"] = time.monotonic_ns() - started
                stats["succeeded"] = True
            finally:
                if args.measure or args.memory_per_job:
                    import resource
                    stats["peak_child_rss_kib"] = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
                state["last_build"] = stats
                state["last_used"] = time.time()
                atomic_json(workspace / "state.json", state)
            return
        key = args.profile or index.get("current", "")
        if args.profile and key == str(base / Path(key).name):
            key = Path(key).name
        if key not in index["profiles"]:
            if args.profile:
                raise RuntimeError("unknown workspace profile. Use the profile_id from omktr --workspace list")
            raise RuntimeError("workspace has no selected configuration; run with --source first")
        workspace, state = read_profile(base, key)
        if args.action != "status":
            check_owner(state, owner)
        if args.action == "pack":
            print(json.dumps(pack(workspace, state, args.compression)))
        elif args.action in ("unpack", "portage-enter"):
            if owner and state.get("owner") != owner:
                raise WorkspaceBusy("workspace is leased to a different Portage build")
            if owner:
                require_synchronized(state)
            unpack(workspace, state)
            if owner:
                state["last_used"] = time.time()
                atomic_json(workspace / "state.json", state)
                source, build = paths(workspace, state)
                makefile = build / "Makefile"
                if os.environ.get("EBUILD_PHASE") == "compile" and makefile.exists():
                    for line in makefile.read_text(errors="replace").splitlines():
                        if line.startswith("AMDEP_TRUE") and "=" in line and line.split("=", 1)[1].strip().startswith("#"):
                            raise RuntimeError("persistent Automake builds require --enable-dependency-tracking")
                print(str(source) + "\n" + str(build))
        elif args.action == "path":
            unpack(workspace, state)
            print(paths(workspace, state)[1])
        else:
            print(json.dumps(dict(name=args.name, profile=str(workspace), profile_id=key, packed=state.get("packed", False),
                                  archive_format=state.get("archive_format", "xz") if state.get("packed") else None,
                                  active_owner=bool(state.get("owner") and owner_busy(state["owner"])),
                                  synchronization_pending=state.get("sync_pending"),
                                  source=state.get("source"), input_count=state.get("input_count", 0),
                                  last_sync=state.get("last_sync"), selection=state.get("selection"),
                                  last_build=state.get("last_build"),
                                  last_used=state["last_used"])))


if __name__ == "__main__":
    try:
        main()
    except WorkspaceCommandError as error:
        print(f"omktr --workspace: {error}", file=sys.stderr)
        raise SystemExit(error.status)
    except (OSError, ValueError, KeyError, RuntimeError, tarfile.TarError, subprocess.SubprocessError) as error:
        print(f"omktr --workspace: {error}", file=sys.stderr)
        raise SystemExit(1)

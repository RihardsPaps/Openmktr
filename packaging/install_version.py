#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Manage verified side-by-side release archives under a user-owned prefix."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tempfile


COMMANDS = ("bin/omktr",)
LEGACY_HELPERS = ("bin/omktr-compare", "bin/omktr-workspace")
HELPERS = ("libexec/openmktr/compare.py", "libexec/openmktr/workspace.py")
VERSION = re.compile(r"v[0-9]+\.[0-9]+\.[0-9]+")
MARKER = "Openmktr versioned install 1\n"


def verify(tree):
    if tree.is_symlink() or not tree.is_dir():
        raise ValueError(f"Not a release directory: {tree}")
    entries = set()
    for file in tree.rglob("*"):
        if file.is_symlink() or not (file.is_file() or file.is_dir()):
            raise ValueError(f"Unexpected release entry: {file}")
        entries.add(file.relative_to(tree).as_posix())
    index = json.loads((tree / "files.json").read_text())
    if not isinstance(index, dict) or not {*COMMANDS, "README.txt", "NOTICE", "LICENSE"} <= index.keys():
        raise ValueError("Release file inventory is incomplete")
    # Versions through v0.15.0 shipped both helpers as commands. Never
    # accept a partial or mixed layout as a complete verified release.
    helpers = index.keys() & {*HELPERS, *LEGACY_HELPERS}
    if helpers == set(LEGACY_HELPERS):
        commands = COMMANDS + LEGACY_HELPERS
    elif helpers == set(HELPERS):
        commands = COMMANDS
    else:
        raise ValueError("Release helper inventory is incomplete or mixed")
    # Only remove directories whose *entire* contents still match the archive.
    expected = {"files.json", *index}
    for name in index:
        path = Path(name)
        if path.is_absolute() or ".." in path.parts or path.as_posix() != name:
            raise ValueError(f"Invalid release path: {name}")
        expected.update(p.as_posix() for p in path.parents if p != Path("."))
    if entries != expected:
        raise ValueError(f"Modified release inventory: {sorted(entries ^ expected)}")
    for name, digest in index.items():
        if hashlib.sha256((tree / name).read_bytes()).hexdigest() != digest:
            raise ValueError(f"Modified file: {tree / name}")
    for name in commands:
        if not os.access(tree / name, os.X_OK):
            raise ValueError(f"Missing executable permission: {name}")
    words = (tree / "README.txt").read_text().split()
    if len(words) < 2 or words[0] != "Openmktr" or not VERSION.fullmatch(words[1]):
        raise ValueError("Cannot identify release from README.txt")
    return words[1], commands


def manage(prefix, source, action, version):
    registry = prefix / "lib/openmktr"
    current = registry / "current"
    marker = registry / "layout-v1"
    commands = COMMANDS
    if not prefix.is_absolute():
        raise ValueError("Supply an absolute prefix")
    if action == "versioned":
        if prefix.resolve().is_relative_to(source.resolve()):
            raise ValueError("Install outside the extracted archive")
        version, commands = verify(source)
        prefix.mkdir(parents=True, exist_ok=True)
    if not version or not VERSION.fullmatch(version):
        raise ValueError("Specify a release version such as v1.0.0")
    target = registry / version
    lock = os.open(prefix, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for directory in (prefix / "bin", prefix / "share", prefix / "lib", registry):
            if directory.is_symlink():
                raise ValueError(f"Refusing a symlinked install directory: {directory}")
        new_install = not registry.exists()
        if not new_install and (marker.is_symlink() or not marker.is_file()
                                or marker.read_text() != MARKER):
            raise ValueError(f"Unrecognized installation: {registry}")
        if action != "versioned":
            installed, commands = verify(target)
            if installed != version:
                raise ValueError("Installed release does not match its directory")
        links = {prefix / name: "../lib/openmktr/current/" + name for name in commands}
        links[prefix / "share/openmktr"] = "../lib/openmktr/current"
        for link, destination in links.items():
            if link.is_symlink():
                if new_install or os.readlink(link) != destination:
                    raise ValueError(f"Unrecognized link: {link}")
            elif link.exists():
                raise ValueError(f"Existing file: {link}")
        if new_install and action == "versioned":
            registry.mkdir(parents=True)
            marker.write_text(MARKER)
        active = None
        if current.is_symlink():
            active = os.readlink(current)
            if not VERSION.fullmatch(active) or (registry / active).is_symlink():
                raise ValueError(f"Unrecognized active release: {active}")
        elif current.exists():
            raise ValueError(f"Unrecognized installation: {current}")
        if action == "remove":
            if version == active:
                if any(VERSION.fullmatch(p.name) and p != target for p in registry.iterdir()):
                    raise ValueError("Switch to another version before removing the active version")
                current.unlink()
                for link in links:
                    if link.is_symlink():
                        link.unlink()
            shutil.rmtree(target)
            print(f"Removed {version}")
            return

        with tempfile.TemporaryDirectory(dir=registry, prefix=".install-") as scratch:
            stage = Path(scratch)
            if action == "versioned":
                if target.exists() or target.is_symlink():
                    raise ValueError(f"{version} already exists. Use --switch to activate it.")
                shutil.copytree(source, stage / version)
                if verify(stage / version) != (version, commands):
                    raise ValueError("Staged version changed")
                (stage / version).rename(target)
            created = []
            try:
                for link, destination in links.items():
                    if not link.is_symlink():
                        link.parent.mkdir(parents=True, exist_ok=True)
                        link.symlink_to(destination)
                        created.append(link)
                (stage / "current").symlink_to(version)
                os.replace(stage / "current", current)
            except OSError:
                for link in created:
                    link.unlink()
                raise
            if not new_install and commands == COMMANDS:
                for name in LEGACY_HELPERS:
                    link = prefix / name
                    if link.is_symlink() and os.readlink(link) == "../lib/openmktr/current/" + name:
                        link.unlink()
        print(f"Active {version} in {prefix / 'bin'}")
    finally:
        os.close(lock)


def main():
    parser = argparse.ArgumentParser()
    actions = parser.add_mutually_exclusive_group(required=True)
    for name in ("versioned", "switch", "remove"):
        actions.add_argument("--" + name, action="store_const", const=name, dest="action")
    parser.add_argument("prefix", type=Path)
    parser.add_argument("version", nargs="?")
    args = parser.parse_args()
    if args.action == "versioned" and args.version:
        parser.error("--versioned takes its version from the release")
    try:
        manage(args.prefix, Path(__file__).resolve().parent, args.action, args.version)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()

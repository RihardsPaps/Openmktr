#!/usr/bin/env python3
"""Package a tested Chimera binary and its corresponding Git source archive.

Copyright 2026 Rihards Paps and Haralds Paps
SPDX-License-Identifier: MPL-2.0
"""

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import tarfile
import zipfile


ROOT = Path(__file__).resolve().parents[1]
LICENSE_FILES = (
    'LICENSE', 'NOTICE', 'LICENSES/Apache-2.0.txt',
    'LICENSES/upstream-AUTHORS.txt', 'LICENSES/upstream-CONTRIBUTORS.txt',
    'docs/LICENSING.md',
)
SUPPORT_FILES = {'libexec/openmktr/compare.py': 'validation/incremental.py',
                 'install.sh': 'packaging/install.sh',
                 'install_version.py': 'packaging/install_version.py',
                 'LICENSES/musl-COPYRIGHT.txt': 'LICENSES/musl-COPYRIGHT.txt',
                 'docs/build-tools.md': 'docs/build-tools.md',
                 'docs/recursive-cache.md': 'docs/recursive-cache.md',
                 'docs/graph-optimizations.md': 'docs/graph-optimizations.md',
                 'docs/make-semantics.md': 'docs/make-semantics.md',
                 'docs/timeline.md': 'docs/timeline.md',
                 'docs/workspace-experiments.md': 'docs/workspace-experiments.md',
                 'docs/workspace-reuse-trial.json': 'docs/workspace-reuse-trial.json',
                 'docs/switching.md': 'docs/switching.md',
                 'docs/tested-features.md': 'docs/tested-features.md',
                 'libexec/openmktr/workspace.py': 'tools/omktr_workspace.py',
                 'docs/workspaces.md': 'docs/workspaces.md',
                 'docs/dependencies.md': 'docs/dependencies.md',
                 'tools/dependencies.json': 'tools/dependencies.json',
                 'tools/chimera-packages.lock': 'tools/chimera-packages.lock',
                 'packaging/gentoo/README.md': 'packaging/gentoo/README.md'}


def musl_interpreter(data, *, static=False, architecture="x86_64"):
    """Inspect an ELF64 little-endian candidate. Validate the native machine and loader."""
    machine = {"x86_64": 62, "aarch64": 183}.get(architecture)
    if (not machine or len(data) < 64 or data[:6] != b'\x7fELF\x02\x01'
            or struct.unpack_from('<H', data, 18)[0] != machine):
        raise ValueError(f'Expected an ELF64 {architecture} executable')
    offset = struct.unpack_from('<Q', data, 32)[0]
    size, count = struct.unpack_from('<HH', data, 54)
    if size < 56 or offset + size * count > len(data):
        raise ValueError('Invalid ELF program header size')
    for index in range(count):
        header = offset + index * size
        kind = struct.unpack_from('<I', data, header)[0]
        if static and kind in (2, 3):
            raise ValueError('Static binary has a dynamic loader or dynamic segment')
        if kind == 3:
            start = struct.unpack_from('<Q', data, header + 8)[0]
            length = struct.unpack_from('<Q', data, header + 32)[0]
            interpreter = data[start:start + length]
            if interpreter != f'/lib/ld-musl-{architecture}.so.1\0'.encode():
                raise ValueError(f'Binary must use the {architecture} musl loader')
            return interpreter[:-1].decode()
    if static:
        if not any(struct.unpack_from('<I', data, offset + i * size)[0] == 1
                   for i in range(count)):
            raise ValueError('Static binary has no loadable segments')
        return None
    raise ValueError('Binary is missing the musl interpreter')


def package(version, revision, repository, output, portable=None):
    if not re.fullmatch(r'v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)', version):
        raise ValueError('Expected vMAJOR.MINOR.PATCH')
    if not re.fullmatch(r'[0-9a-f]{40}', revision):
        raise ValueError('Expected a full Git commit SHA')
    if not re.fullmatch(r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+', repository):
        raise ValueError('Expected owner/repository')
    architecture = platform.machine()
    if platform.system() != 'Linux' or architecture not in ('x86_64', 'aarch64'):
        raise ValueError('Supported package hosts are Linux x86_64 and aarch64')

    prefix = f'openmktr-{version}'
    source = output / f'{prefix}-source.zip'
    files = {'bin/omktr': (ROOT / 'omktr').read_bytes()}
    with zipfile.ZipFile(source) as archive:
        notes_path = f'{prefix}/docs/releases/{version}.md'
        notes = (archive.read(notes_path).decode('utf-8')
                 if notes_path in archive.namelist() else None)
        if archive.read(f'{prefix}/src/main.cc') != (ROOT / 'src/main.cc').read_bytes():
            raise ValueError('Source archive differs from build tree: src/main.cc')
        sources = {name: name for name in LICENSE_FILES} | SUPPORT_FILES
        for destination, source_name in sources.items():
            data = archive.read(f'{prefix}/{source_name}')
            if data != (ROOT / source_name).read_bytes():
                raise ValueError(f'Source archive differs from build tree: {source_name}')
            files[destination] = data

    binary = ROOT / 'omktr'
    version_output = subprocess.check_output([str(binary), '--version'], text=True)
    if f'{version}+{revision}' not in version_output:
        raise ValueError('Binary revision does not match release source')
    interpreter = musl_interpreter(files['bin/omktr'], architecture=architecture)
    dependencies = subprocess.check_output(['ldd', str(binary)], text=True)
    # musl ldd prints randomized load addresses. Keep the actual sonames and
    # loader paths, which are what users need to diagnose missing libraries.
    dependencies = re.sub(r' \(0x[0-9a-fA-F]+\)(?=\s*$)', '', dependencies, flags=re.M)
    if any(name in dependencies for name in ('libstdc++', 'libgcc_s', 'libc.so.6')):
        raise ValueError('Binary has an unwanted GNU runtime dependency')
    source_url = f'https://github.com/{repository}/releases/download/{version}/{source.name}'
    instructions = f'''The optional `omktr --workspace` frontend additionally requires Python 3.14 or
newer with its standard-library lzma module (and compression.zstd or the
distribution zstd executable for Zstandard).
Ninja workflows require Ninja 1.13.2 or newer. See docs/workspaces.md for persistent
incremental workspaces and idle compression. The tested toolchain versions and
reference image digest are included in tools/dependencies.json and
tools/chimera-packages.lock; see docs/dependencies.md for the upgrade policy.

Inside the extracted directory, run ./bin/omktr --version.
For use without installation, run export PATH="$PWD/bin:$PATH" before changing
directories. Run ninja --version before trying omktr --ninja.

For an optional local installation, choose one command from the first install.
  sh install.sh "$HOME/.local"
  sh install.sh --versioned "$HOME/.local"  # keep versions side by side
Then run export PATH="$HOME/.local/bin:$PATH" and omktr --version.
See docs/switching.md for switching and removal, docs/build-tools.md for
editor integration, profiles and optional comparison with external GNU Make.
Keep the accompanying
LICENSE, NOTICE, LICENSES/, and docs/LICENSING.md when redistributing it.
Fork contributions use MPL 2.0; upstream material retains Apache 2.0 terms.
Corresponding source is available alongside this binary at:
{source_url}
The source can also be obtained from commit {revision} at:
https://github.com/{repository}/tree/{revision}

'''
    readme = f'''Openmktr {version} for Linux {architecture} with musl
Source commit: {revision}

This dynamically linked binary requires musl and the shared libraries listed in
runtime-dependencies.txt. The default build embeds LLVM libc++ and libc++abi
when their archives are available. Install the listed shared libraries from
your musl distribution. Ninja is required for generated
graphs; recipes use the shell and tools supplied by your Makefile.
{instructions}Build-time runtime dependencies (paths refer to the test container):
{dependencies}
'''
    files['README.txt'] = readme.encode()
    files['runtime-dependencies.txt'] = (
        f'ELF interpreter: {interpreter}\n{dependencies}').encode()
    binary_archive = output / f'{prefix}-linux-{architecture}-musl.tar.gz'
    assets = [source, binary_archive]
    write_archive(binary_archive, prefix, files)
    if portable:
        portable = portable.resolve()
        data = portable.read_bytes()
        musl_interpreter(data, static=True, architecture=architecture)
        if subprocess.check_output([str(portable), '--version'], text=True) != version_output:
            raise ValueError('Static binary revision differs from tested binary')
        files['bin/omktr'] = data
        files['runtime-dependencies.txt'] = b'No ELF interpreter or shared libraries.\n'
        files['README.txt'] = (
            f'Openmktr {version} for Linux {architecture}, statically linked with musl\n'
            f'Source commit: {revision}\n\n'
            'No shared runtime libraries are required. Use /bin/sh and the tools\n'
            'specified by your Makefile. The musl notice is in LICENSES/.\n' +
            instructions
        ).encode()
        assets.append(output / f'{prefix}-linux-{architecture}-static.tar.gz')
        write_archive(assets[-1], prefix, files)
        deb_arch = {"x86_64": "amd64", "aarch64": "arm64"}[architecture]
        deb = output / f"openmktr_{version[1:]}_{deb_arch}.deb"
        deb_readme = (f'Openmktr {version} for Linux {architecture}, statically linked with musl\n'
                      f'Source commit: {revision}\nCorresponding source: {source_url}\n\n'
                      'Use omktr --ninja for managed builds with Ninja 1.13.2 or newer.\n'
                      'See docs/build-tools.md for usage and docs/LICENSING.md for terms.\n')
        write_deb(deb, version[1:], deb_arch, files | {'README.txt': deb_readme.encode()})
        assets.append(deb)
    checksums = ''.join(
        f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}\n'
        for path in assets
    )
    (output / 'SHA256SUMS').write_text(checksums, encoding='utf-8')
    if not notes and portable:
        notes = (f'Openmktr {version} (source revision {revision})\n\n'
                 f'Linux {architecture}: choose the Debian package, static archive, '
                 'or the musl archive for Chimera. Verify SHA256SUMS before installation. '
                 'The source ZIP, notices and installation instructions accompany the binaries.\n')
    write_notes(version, revision, notes, output, architecture)


def write_deb(path, version, arch, files):
    """Build a reproducible deb(5) archive from the verified static payload."""
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))
    control = (f"Package: openmktr\nVersion: {version}\nArchitecture: {arch}\n"
               "Section: devel\nPriority: optional\n"
               "Maintainer: Openmktr contributors <rihardspaps6@gmail.com>\n"
               "Suggests: ninja-build (>= 1.13.2), python3 (>= 3.11)\n"
               "Description: Makefile executor and Ninja graph generator\n").encode()

    def bundle(entries, executable=False):
        output = io.BytesIO()
        with gzip.GzipFile(fileobj=output, mode="wb", mtime=epoch) as stream, \
                tarfile.open(fileobj=stream, mode="w", format=tarfile.USTAR_FORMAT) as archive:
            for name, data in sorted(entries.items()):
                member = tarfile.TarInfo("./" + name)
                member.mtime = epoch
                member.mode = 0o755 if executable and name.startswith("usr/bin/") else 0o644
                member.size = len(data)
                archive.addfile(member, io.BytesIO(data))
        return output.getvalue()

    doc = "usr/share/doc/openmktr/"
    data = {"usr/" + key if key.startswith(("bin/", "libexec/")) else doc + key: value
            for key, value in files.items() if key not in ("install.sh", "install_version.py")}
    data[doc + "copyright"] = files["NOTICE"] + b"\n" + files["docs/LICENSING.md"]
    # Three short-name ar members, each aligned to an even byte offset.
    with path.open("wb") as output:
        output.write(b"!<arch>\n")
        for name, payload in (("debian-binary", b"2.0\n"),
                              ("control.tar.gz", bundle({"control": control})),
                              ("data.tar.gz", bundle(data, True))):
            header = f"{name:<16}{epoch:<12}{0:<6}{0:<6}{100644:<8}{len(payload):<10}\x60\n"
            if len(header) != 60:
                raise ValueError("Debian archive field exceeds ar header capacity")
            output.write(header.encode())
            output.write(payload)
            if len(payload) % 2:
                output.write(b"\n")


def write_archive(binary_archive, prefix, files):
    epoch = int(os.environ.get('SOURCE_DATE_EPOCH', '0'))
    if not 0 <= epoch <= 0xffffffff:
        raise ValueError('SOURCE_DATE_EPOCH is outside the gzip timestamp range')
    index = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    files = {**files, 'files.json': (json.dumps(index, sort_keys=True) + '\n').encode()}
    # Suppress the destination filename in the gzip header as well as its
    # wall-clock timestamp. Do not mutate the caller's reusable payload map.
    with binary_archive.open('wb') as output, \
            gzip.GzipFile(filename='', mode='wb', fileobj=output, mtime=epoch, compresslevel=9) as stream, \
            tarfile.open(fileobj=stream, mode='w') as archive:
        for name, data in sorted(files.items()):
            info = tarfile.TarInfo(f'{prefix}/{name}')
            info.size = len(data)
            info.mtime = epoch
            info.mode = 0o755 if name.startswith('bin/') else 0o644
            archive.addfile(info, io.BytesIO(data))

    # Verify the distributed bytes and executable permissions before upload.
    with tarfile.open(binary_archive) as archive:
        for name, data in files.items():
            member = archive.getmember(f'{prefix}/{name}')
            if archive.extractfile(member).read() != data:
                raise ValueError(f'Archive verification failed: {name}')
            if name.startswith('bin/') and member.mode != 0o755:
                raise ValueError('Archived binary is not executable')


def write_notes(version, revision, notes, output, architecture):
    default_notes = (
        f'Openmktr {version} reads Makefiles, executes targets in parallel, '
        'and generates Ninja build graphs.\n\n'
        f'Source revision: `{revision}`.\n\n'
        f'Assets include the versioned source ZIP, a Linux {architecture} musl binary '
        'archive with licenses and source-access information, and SHA256SUMS. '
        'The binary requires musl and compatible runtime libraries. '
        'See README.txt and runtime-dependencies.txt inside the archive.\n\n'
        'The release pipeline passed the Chimera unit tests, version generator, '
        'correctness, Make compatibility regressions, direct/Ninja snapshot '
        'regressions, include-dump smoke test, and ASan/UBSan checks before '
        'packaging. Other platforms are best effort; Makefile compatibility '
        'depends on the project and build mode.\n')
    (output / 'release-notes.md').write_text(notes or default_notes, encoding='utf-8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', required=True)
    parser.add_argument('--revision', required=True)
    parser.add_argument('--repository', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--portable', type=Path, help='Tested fully static release binary')
    args = parser.parse_args()
    package(args.version, args.revision, args.repository, args.output, args.portable)

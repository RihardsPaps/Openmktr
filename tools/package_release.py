#!/usr/bin/env python3
"""Package a tested Chimera binary and its corresponding Git source archive.

Copyright 2026 Rihards Paps and Haralds Paps
SPDX-License-Identifier: MPL-2.0
"""

import argparse
import hashlib
import io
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
SUPPORT_FILES = {'bin/omktr-compare': 'validation/incremental.py',
                 'install.sh': 'packaging/install.sh',
                 'LICENSES/musl-COPYRIGHT.txt': 'LICENSES/musl-COPYRIGHT.txt',
                 'docs/build-tools.md': 'docs/build-tools.md',
                 'bin/omktr-workspace': 'tools/omktr_workspace.py',
                 'docs/workspaces.md': 'docs/workspaces.md',
                 'docs/dependencies.md': 'docs/dependencies.md',
                 'tools/dependencies.json': 'tools/dependencies.json',
                 'tools/chimera-packages.lock': 'tools/chimera-packages.lock',
                 'packaging/gentoo/README.md': 'packaging/gentoo/README.md'}


def musl_interpreter(data, *, static=False):
    """Read PT_INTERP from an ELF64 little-endian x86_64 executable."""
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', data, 18)[0] != 62:
        raise ValueError('Expected an ELF64 x86_64 executable')
    offset = struct.unpack_from('<Q', data, 32)[0]
    size, count = struct.unpack_from('<HH', data, 54)
    if size < 56:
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
            if interpreter != b'/lib/ld-musl-x86_64.so.1\0':
                raise ValueError('Binary must use the x86_64 musl loader')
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
    if platform.system() != 'Linux' or platform.machine() != 'x86_64':
        raise ValueError('This release package supports Linux x86_64 only')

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
    interpreter = musl_interpreter(files['bin/omktr'])
    dependencies = subprocess.check_output(['ldd', str(binary)], text=True)
    if any(name in dependencies for name in ('libstdc++', 'libgcc_s', 'libc.so.6')):
        raise ValueError('Binary has an unwanted GNU runtime dependency')
    source_url = f'https://github.com/{repository}/releases/download/{version}/{source.name}'
    instructions = f'''The optional `omktr workspace` frontend additionally requires Python 3.14 or
newer with its standard-library lzma module (and compression.zstd or the
distribution zstd executable for Zstandard).
Ninja workflows require Ninja 1.13.2 or newer. See docs/workspaces.md for persistent
incremental workspaces and idle compression. The tested toolchain versions and
reference image digest are included in tools/dependencies.json and
tools/chimera-packages.lock; see docs/dependencies.md for the upgrade policy.

For an optional local installation, run sh install.sh "$HOME/.local" from
the extracted directory. See docs/build-tools.md for editor integration,
dependency checks, profiles and optional comparison with external GNU Make.
Extract this archive, then run ./{prefix}/bin/omktr --version. Keep the accompanying
LICENSE, NOTICE, LICENSES/, and docs/LICENSING.md when redistributing it.
Fork contributions use MPL 2.0; upstream material retains Apache 2.0 terms.
Corresponding source is available alongside this binary at:
{source_url}
The source can also be obtained from commit {revision} at:
https://github.com/{repository}/tree/{revision}

'''
    readme = f'''Openmktr {version} for Linux x86_64 with musl
Source commit: {revision}

This dynamically linked binary was built and tested in the pinned Chimera
image from Dockerfile. It requires musl and the shared libraries listed in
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
    binary_archive = output / f'{prefix}-linux-x86_64-musl.tar.gz'
    assets = [source, binary_archive]
    write_archive(binary_archive, prefix, files)
    if portable:
        portable = portable.resolve()
        data = portable.read_bytes()
        musl_interpreter(data, static=True)
        if subprocess.check_output([str(portable), '--version'], text=True) != version_output:
            raise ValueError('Static binary revision differs from tested binary')
        files['bin/omktr'] = data
        files['runtime-dependencies.txt'] = b'No ELF interpreter or shared libraries.\n'
        files['README.txt'] = (
            f'Openmktr {version} for Linux x86_64, statically linked with musl\n'
            f'Source commit: {revision}\n\n'
            'No shared runtime libraries are required. Use /bin/sh and the tools\n'
            'specified by your Makefile. The musl notice is in LICENSES/.\n' +
            instructions
        ).encode()
        assets.append(output / f'{prefix}-linux-x86_64-static.tar.gz')
        write_archive(assets[-1], prefix, files)
    checksums = ''.join(
        f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}\n'
        for path in assets
    )
    (output / 'SHA256SUMS').write_text(checksums, encoding='utf-8')
    if not notes and portable:
        notes = (f'Openmktr {version} (source revision {revision})\n\n'
                 'Linux x86_64: choose the static archive for a standalone binary, '
                 'or the musl archive for Chimera. Verify SHA256SUMS before installation. '
                 'The source ZIP, notices and installation instructions accompany the binaries.\n')
    write_notes(version, revision, notes, output)


def write_archive(binary_archive, prefix, files):
    with tarfile.open(binary_archive, 'w:gz') as archive:
        for name, data in files.items():
            info = tarfile.TarInfo(f'{prefix}/{name}')
            info.size = len(data)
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


def write_notes(version, revision, notes, output):
    default_notes = (
        f'Openmktr {version} reads Makefiles, executes targets in parallel, '
        'and generates Ninja build graphs.\n\n'
        f'Source revision: `{revision}`.\n\n'
        'Assets include the versioned source ZIP, a Linux x86_64 musl binary '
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

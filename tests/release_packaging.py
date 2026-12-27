#!/usr/bin/env python3
"""Check release archive contents and rejection of incompatible binaries.

Copyright 2026 Rihards Paps and Haralds Paps
SPDX-License-Identifier: MPL-2.0
"""

import hashlib
import io
import importlib.util
from pathlib import Path
import os
import re
import struct
import subprocess
import tarfile
import tempfile
import time
import unittest
from unittest.mock import patch
import zipfile


SPEC = importlib.util.spec_from_file_location(
    'package_release', Path(__file__).resolve().parents[1] / 'tools/package_release.py')
RELEASE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RELEASE)
VERSION = 'v0.1.0'
REVISION = 'a' * 40


def elf_binary(loader=b'/lib/ld-musl-x86_64.so.1\0'):
    data = bytearray(120)
    data[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<H', data, 18, 62)
    struct.pack_into('<Q', data, 32, 64)
    struct.pack_into('<HH', data, 54, 56, 1)
    struct.pack_into('<I', data, 64, 3)
    struct.pack_into('<Q', data, 72, 120)
    struct.pack_into('<Q', data, 96, len(loader))
    return bytes(data) + loader


class ReleasePackagingTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.output = self.root / 'dist'
        self.output.mkdir()
        for name in (*RELEASE.LICENSE_FILES, 'src/main.cc', *RELEASE.SUPPORT_FILES.values()):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f'fixture: {name}', encoding='utf-8')
        (self.root / 'omktr').write_bytes(elf_binary())
        self.source = self.output / f'openmktr-{VERSION}-source.zip'
        self.write_source()
        patcher = patch.object(RELEASE, 'ROOT', self.root)
        patcher.start()
        self.addCleanup(patcher.stop)
        for target, value in (('system', 'Linux'), ('machine', 'x86_64')):
            patcher = patch.object(RELEASE.platform, target, return_value=value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.version_output = f'Openmktr {VERSION}+{REVISION}\n'
        self.dependencies = '/lib/ld-musl-x86_64.so.1\nlibc++.so.1\n'
        patcher = patch.object(RELEASE.subprocess, 'check_output', side_effect=self.command)
        patcher.start()
        self.addCleanup(patcher.stop)

    def write_source(self, corrupt_license=False):
        with zipfile.ZipFile(self.source, 'w') as archive:
            for name in (*RELEASE.LICENSE_FILES, 'src/main.cc', *RELEASE.SUPPORT_FILES.values()):
                data = (self.root / name).read_bytes()
                if corrupt_license and name == 'LICENSE':
                    data = b'wrong license'
                archive.writestr(f'openmktr-{VERSION}/{name}', data)

    def command(self, args, **kwargs):
        return self.dependencies if args[0] == 'ldd' else self.version_output

    def package(self):
        RELEASE.package(VERSION, REVISION, 'owner/repo', self.output)

    def test_complete_distribution(self):
        self.package()
        notes = (self.output / 'release-notes.md').read_text(encoding='utf-8')
        self.assertIn(f'Openmktr {VERSION}', notes)
        self.assertIn(REVISION, notes)
        binary_archive = self.output / f'openmktr-{VERSION}-linux-x86_64-musl.tar.gz'
        with tarfile.open(binary_archive) as archive:
            for name in RELEASE.LICENSE_FILES:
                self.assertEqual(archive.extractfile(f'openmktr-{VERSION}/{name}').read(),
                                 (self.root / name).read_bytes())
            binary = archive.getmember(f'openmktr-{VERSION}/bin/omktr')
            self.assertEqual(binary.mode, 0o755)
            self.assertEqual(archive.extractfile(binary).read(), elf_binary())
            helper = archive.getmember(f'openmktr-{VERSION}/libexec/openmktr/workspace.py')
            self.assertEqual(helper.mode, 0o644)
            self.assertEqual(archive.extractfile(helper).read(),
                             (self.root / 'tools/omktr_workspace.py').read_bytes())
            readme = archive.extractfile(f'openmktr-{VERSION}/README.txt').read().decode()
            self.assertIn(f'/releases/download/{VERSION}/{self.source.name}', readme)
            self.assertIn('dynamically linked', readme)
            command_path = re.search(r'run \./(\S+) --version', readme).group(1)
            self.assertEqual(command_path, "bin/omktr")
            self.assertEqual(archive.getmember(f"openmktr-{VERSION}/{command_path}"), binary)
            self.assertIn('export PATH="$PWD/bin:$PATH"', readme)
            self.assertIn('sh install.sh --versioned', readme)
        checksums = (self.output / 'SHA256SUMS').read_text().splitlines()
        self.assertEqual(len(checksums), 2)
        for line in checksums:
            digest, name = line.split('  ')
            self.assertEqual(digest, hashlib.sha256((self.output / name).read_bytes()).hexdigest())

    def test_versioned_release_notes(self):
        notes = "## What's new\n\n- Faster builds — by default.\n"
        with zipfile.ZipFile(self.source, 'a') as archive:
            archive.writestr(f'openmktr-{VERSION}/docs/releases/{VERSION}.md', notes)
            archive.writestr(f'openmktr-{VERSION}/docs/releases/v0.2.0.md', 'Other release')
        self.package()
        self.assertEqual((self.output / 'release-notes.md').read_text(encoding='utf-8'), notes)

    def test_prefix_install_and_existing_command_protection(self):
        install = Path(__file__).resolve().parents[1] / 'packaging/install.sh'
        (self.root / 'packaging/install.sh').write_bytes(install.read_bytes())
        self.write_source()
        self.package()
        name = self.output / f'openmktr-{VERSION}-linux-x86_64-musl.tar.gz'
        with tarfile.open(name) as archive:
            archive.extractall(self.root / 'extracted', filter='data')
        source = self.root / 'extracted' / f'openmktr-{VERSION}'
        prefix = self.root / 'local prefix'
        command = ['sh', source / 'install.sh', prefix]
        subprocess.run(command, check=True, capture_output=True)
        self.assertEqual(list((prefix / 'bin').iterdir()), [prefix / 'bin/omktr'])
        self.assertTrue((prefix / 'bin/omktr').stat().st_mode & 0o111)
        for helper in ('workspace.py', 'compare.py'):
            self.assertTrue((prefix / 'libexec/openmktr' / helper).is_file())
        self.assertTrue((prefix / 'share/openmktr/NOTICE').is_file())
        self.assertFalse(os.path.lexists(prefix / "bin/omktr-make"))
        self.assertFalse((prefix / "bin/make").exists())
        (prefix / 'bin/omktr').write_text('existing command')
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
        self.assertEqual((prefix / 'bin/omktr').read_text(), 'existing command')
        second = self.root / 'existing-data'
        metadata = second / 'share/openmktr/NOTICE'
        metadata.parent.mkdir(parents=True)
        metadata.write_text('preserve')
        self.assertNotEqual(subprocess.run(
            ['sh', source / 'install.sh', second], capture_output=True).returncode, 0)
        self.assertEqual(metadata.read_text(), 'preserve')

    def test_archive_metadata_is_deterministic_across_clock_directory_and_order(self):
        payload = {'bin/omktr': b'binary', 'docs/help': b'documentation'}
        a = self.root / 'first.tar.gz'
        b = self.output / 'second.tar.gz'
        with patch.dict(os.environ, SOURCE_DATE_EPOCH='123456789'):
            RELEASE.write_archive(a, 'release', payload)
            time.sleep(1.01)
            RELEASE.write_archive(b, 'release', dict(reversed(list(payload.items()))))
        self.assertEqual(hashlib.sha256(a.read_bytes()).digest(), hashlib.sha256(b.read_bytes()).digest())
        self.assertEqual(int.from_bytes(a.read_bytes()[4:8], 'little'), 123456789)
        with tarfile.open(a) as archive:
            self.assertEqual(archive.getnames(), sorted(archive.getnames()))
            for item in archive:
                self.assertEqual((item.mtime, item.uid, item.gid), (123456789, 0, 0))
        with patch.dict(os.environ, SOURCE_DATE_EPOCH='-1'), self.assertRaises(ValueError):
            RELEASE.write_archive(a, 'release', payload)

    def test_release_payload_has_no_address_randomization(self):
        archive = self.output / f'openmktr-{VERSION}-linux-x86_64-musl.tar.gz'
        self.dependencies = 'libc++.so.1 => /lib/libc++.so.1 (0x746bc1)\n'
        self.package()
        first = archive.read_bytes()
        self.dependencies = self.dependencies.replace('746bc1', '998abc')
        self.package()
        self.assertEqual(archive.read_bytes(), first)

    def release(self, version, legacy=False):
        archive = self.output / f'{version}.tar.gz'
        package = Path(__file__).resolve().parents[1] / "packaging"
        files = {'install.sh': (package / 'install.sh').read_bytes(),
                 'install_version.py': (package / 'install_version.py').read_bytes(),
                 'LICENSE': b'test', 'NOTICE': b'test',
                 'README.txt': f'Openmktr {version} for Linux\n'.encode()}
        files['bin/omktr'] = f'{version}-omktr'.encode()
        for helper in ('workspace', 'compare'):
            name = 'bin/omktr-' + helper if legacy else 'libexec/openmktr/' + helper + '.py'
            files[name] = version.encode()
        RELEASE.write_archive(archive, version, files)
        with tarfile.open(archive) as bundle:
            bundle.extractall(self.output, filter='data')
        return self.output / version

    def test_upgrade_from_legacy_commands_and_rollback(self):
        old = self.release('v0.15.0', legacy=True)
        new = self.release('v0.16.0')
        prefix = self.root / 'prefix'
        helpers = [prefix / 'bin' / ('omktr-' + name) for name in ('compare', 'workspace')]

        def run(action, *args):
            subprocess.run(['sh', new / 'install.sh', action, prefix, *args],
                           check=True, capture_output=True)

        subprocess.run(['sh', old / 'install.sh', '--versioned', prefix], check=True)
        self.assertTrue(all(p.is_file() for p in helpers))
        run('--versioned')
        self.assertFalse(any(os.path.lexists(p) for p in helpers))
        run('--switch', 'v0.15.0')
        self.assertTrue(all(p.read_text() == 'v0.15.0' for p in helpers))
        run('--switch', 'v0.16.0')
        self.assertFalse(any(os.path.lexists(p) for p in helpers))
        run('--remove', 'v0.15.0')
        self.assertFalse((prefix / 'lib/openmktr/v0.15.0').exists())

    def test_versioned_install_switch_and_safe_removal(self):
        old = self.release('v1.0.0')
        new = self.release('v1.0.1')
        prefix = self.root / 'user prefix'
        def run(source, action, *args, success=True):
            result = subprocess.run(['sh', source / 'install.sh', action, prefix, *args],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode == 0, success, result.stderr)

        run(old, '--versioned')
        run(new, '--versioned')
        run(old, '--remove', 'v1.0.1', success=False)
        run(old, '--switch', 'v1.0.0')
        self.assertEqual(list((prefix / 'bin').iterdir()), [prefix / 'bin/omktr'])
        self.assertEqual((prefix / 'bin/omktr').read_text(), 'v1.0.0-omktr')
        self.assertFalse(os.path.lexists(prefix / "bin/omktr-make"))
        self.assertTrue((prefix / 'share/openmktr/NOTICE').exists())
        stray = prefix / 'lib/openmktr/v1.0.1/unknown'
        stray.write_text('unmanaged data')
        run(old, '--remove', 'v1.0.1', success=False)
        self.assertEqual(stray.read_text(), 'unmanaged data')
        stray.unlink()
        run(new, '--remove', 'v1.0.1')
        run(old, '--remove', 'v1.0.0')
        self.assertFalse((prefix / 'bin/omktr').is_symlink())
        (prefix / 'bin/omktr').write_text('user')
        run(old, '--versioned', success=False)
        self.assertEqual((prefix / 'bin/omktr').read_text(), 'user')

    def test_versioned_interruption_and_incomplete_release_leave_old_install(self):
        old = self.release('v1.0.0')
        new = self.release('v1.0.1')
        spec = importlib.util.spec_from_file_location(
            "installer", Path(__file__).resolve().parents[1] / "packaging/install_version.py")
        installer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(installer)
        prefix = self.root / "prefix"
        installer.manage(prefix, old, 'versioned', None)
        with patch.object(os, 'replace', side_effect=InterruptedError), self.assertRaises(InterruptedError):
            installer.manage(prefix, new, 'versioned', None)
        self.assertEqual((prefix / 'bin/omktr').read_text(), 'v1.0.0-omktr')
        installer.manage(prefix, new, 'switch', 'v1.0.1')
        (prefix / 'lib/openmktr/v1.0.0/libexec/openmktr/compare.py').unlink()
        with self.assertRaisesRegex(ValueError, 'inventory'):
            installer.manage(prefix, old, 'switch', 'v1.0.0')
        self.assertEqual((prefix / 'bin/omktr').read_text(), 'v1.0.1-omktr')

    def test_static_asset_is_verified_and_checksummed(self):
        portable = self.root / "omktr-static"
        portable.write_bytes(elf_binary())
        with self.assertRaisesRegex(ValueError, 'dynamic loader'):
            RELEASE.package(VERSION, REVISION, 'owner/repo', self.output, portable)
        data = bytearray(elf_binary(b''))
        struct.pack_into('<I', data, 64, 1)
        portable.write_bytes(data)
        RELEASE.package(VERSION, REVISION, 'owner/repo', self.output, portable)
        name = f'openmktr-{VERSION}-linux-x86_64-static.tar.gz'
        self.assertIn(name, (self.output / 'SHA256SUMS').read_text())
        with tarfile.open(self.output / name) as archive:
            root = f'openmktr-{VERSION}'
            self.assertEqual(archive.extractfile(f'{root}/bin/omktr').read(), data)
            self.assertIn(b'statically linked', archive.extractfile(f'{root}/README.txt').read())
            for file in ('install.sh', 'LICENSES/musl-COPYRIGHT.txt', 'libexec/openmktr/compare.py'):
                self.assertTrue(archive.getmember(f'{root}/{file}').isfile())

    def test_debian_package(self):
        portable = self.root / "static"
        data = bytearray(elf_binary(b''))
        struct.pack_into('<I', data, 64, 1)
        portable.write_bytes(data)
        RELEASE.package(VERSION, REVISION, 'owner/repo', self.output, portable)
        path = self.output / 'openmktr_0.1.0_amd64.deb'
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        self.assertIn(f"{digest}  {path.name}", (self.output / 'SHA256SUMS').read_text())
        with path.open('rb') as stream:
            self.assertEqual(stream.read(8), b'!<arch>\n')
            def read(name):
                header = stream.read(60)
                self.assertEqual(header[:16].strip().decode(), name)
                length = int(header[48:58])
                payload = stream.read(length)
                if length % 2:
                    self.assertEqual(stream.read(1), b'\n')
                return payload
            self.assertEqual(read('debian-binary'), b'2.0\n')
            with tarfile.open(fileobj=io.BytesIO(read('control.tar.gz'))) as bundle:
                self.assertIn(b'Architecture: amd64', bundle.extractfile('./control').read())
            with tarfile.open(fileobj=io.BytesIO(read('data.tar.gz'))) as bundle:
                self.assertEqual(bundle.extractfile('./usr/bin/omktr').read(), data)
                self.assertNotIn('./usr/bin/omktr-make', bundle.getnames())
                self.assertIn('./usr/share/doc/openmktr/copyright', bundle.getnames())
                self.assertNotIn('./usr/bin/make', bundle.getnames())
            self.assertFalse(stream.read())

    def test_reject_mismatched_license(self):
        self.write_source(corrupt_license=True)
        with self.assertRaisesRegex(ValueError, 'LICENSE'):
            self.package()

    def test_reject_mismatched_revision(self):
        self.version_output = 'unversioned'
        with self.assertRaisesRegex(ValueError, 'revision'):
            self.package()

    def test_reject_glibc_loader(self):
        (self.root / 'omktr').write_bytes(elf_binary(b'/lib64/ld-linux-x86-64.so.2\0'))
        with self.assertRaisesRegex(ValueError, 'musl loader'):
            self.package()

    def test_native_arm_packages_require_matching_elf(self):
        arm = bytearray(elf_binary(b'/lib/ld-musl-aarch64.so.1\0'))
        struct.pack_into('<H', arm, 18, 183)
        self.assertEqual(RELEASE.musl_interpreter(arm, architecture='aarch64'),
                         '/lib/ld-musl-aarch64.so.1')
        with self.assertRaisesRegex(ValueError, 'x86_64'):
            RELEASE.musl_interpreter(arm)
        with self.assertRaisesRegex(ValueError, 'program header'):
            RELEASE.musl_interpreter(arm[:100], architecture='aarch64')
        with patch.object(RELEASE.platform, 'machine', return_value='aarch64'):
            with self.assertRaisesRegex(ValueError, 'aarch64'):
                self.package()
            (self.root / 'omktr').write_bytes(arm)
            self.dependencies = '/lib/ld-musl-aarch64.so.1'
            self.package()
            self.assertTrue((self.output / f'openmktr-{VERSION}-linux-aarch64-musl.tar.gz').exists())
            static = bytearray(arm[:120])
            struct.pack_into('<I', static, 64, 1)
            portable = self.root / 'omktr-static'
            portable.write_bytes(static)
            RELEASE.package(VERSION, REVISION, 'owner/repo', self.output, portable)
            self.assertTrue((self.output / 'openmktr_0.1.0_arm64.deb').exists())

    def test_reject_gnu_runtime(self):
        self.dependencies += 'libgcc_s.so.1\n'
        with self.assertRaisesRegex(ValueError, 'GNU runtime'):
            self.package()

    def test_reject_invalid_version(self):
        with self.assertRaisesRegex(ValueError, 'vMAJOR'):
            RELEASE.package('../bad', REVISION, 'owner/repo', self.output)


if __name__ == '__main__':
    unittest.main()

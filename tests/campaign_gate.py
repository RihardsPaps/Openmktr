#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Gate failure evidence survives fixture cleanup; source races cannot pass."""
import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'validation'))
import campaign_gate as gate


@unittest.skipUnless(os.name=='posix' and hasattr(os,'pidfd_open'),'Linux process deadlines required')
class Gate(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root=Path(self.temp.name)
        for directory in ('src','tests','out/sanitized','testcase/dump'):
            (self.root/directory).mkdir(parents=True,exist_ok=True)
        (self.root/'build.ninja').write_text('# fixture\n')
        (self.root/'src/probe.cc').write_text('original\n')
        unit=self.root/'out/session_test'
        unit.write_text('#!/bin/sh\nexit 0\n'); unit.chmod(0o755)
        sanitized=self.root/'out/sanitized/session_test'
        sanitized.write_bytes(unit.read_bytes()); sanitized.chmod(0o755)
        for name in ('correctness','regression'):
            (self.root/'tests'/(name+'.py')).write_text('pass\n')
        (self.root/'testcase/dump/run.sh').write_text('exit 0\n')

    def run_gate(self,sanitized=False,report_name='report'):
        # Pure fixtures may run on Docker overlay; real campaign gate storage
        # still goes through the independently tested local-path guard.
        with mock.patch.object(gate,'require_local_path'),mock.patch.object(gate,'UNITS',('session',)), \
                mock.patch.object(gate,'NORMAL',('correctness',)), \
                mock.patch.object(gate,'SANITIZED',('correctness',)),contextlib.redirect_stdout(io.StringIO()):
            return gate.run_gate(self.root,Path(sys.executable),self.root/report_name,sanitized)

    def sanitizer_unit(self,body):
        path=self.root/'out/sanitized/session_test'
        path.write_text('#!'+sys.executable+'\n'+body)
        path.chmod(0o755)

    def test_recovering_sanitizer_diagnostic_cannot_pass_exit_zero(self):
        for index,message in enumerate(('src/eval.cc:27:9: runtime error: invalid bool',
                '/usr/include/c++/v1/string:27:9: runtime error: invalid reference',
                'UndefinedBehaviorSanitizer:DEADLYSIGNAL',
                '==123==ERROR: AddressSanitizer: heap-use-after-free',
                'SUMMARY: LeakSanitizer: detected memory leaks')):
            with self.subTest(message=message):
                self.sanitizer_unit('print('+repr(message)+')\n')
                name='report-'+str(index)
                with self.assertRaisesRegex(RuntimeError,'sanitizer diagnostic'):
                    self.run_gate(sanitized=True,report_name=name)
                receipt=json.loads((self.root/name/'receipt.json').read_text())
                self.assertEqual(receipt['status'],'failed')
                check=receipt['sanitizer_checks'][0]
                self.assertEqual(check['command_status'],0)
                self.assertTrue(check['diagnostics'])
                self.assertEqual(receipt['resource_totals']['incomplete_commands'],0)
                records=[json.loads(line) for line in (self.root/name/'commands.jsonl').read_text().splitlines()]
                self.assertEqual(records[-1]['status'],0)

    def test_captured_child_private_report_cannot_pass_exit_zero(self):
        child=('import os,pathlib\n'
               'opts=dict(x.split("=",1) for x in os.environ.get("UBSAN_OPTIONS","").split(":") if "=" in x)\n'
               'p=pathlib.Path(opts.get("log_path","report/sanitizers/session_test/ubsan")+".4242")\n'
               'p.parent.mkdir(parents=True,exist_ok=True)\n'
               'p.write_text("hidden child report\\n")\n')
        self.sanitizer_unit('import subprocess,sys\nsubprocess.run([sys.executable,"-c",'+
                            repr(child)+'],capture_output=True,check=True)\n')
        with self.assertRaisesRegex(RuntimeError,'sanitizer diagnostic'):
            self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        check=receipt['sanitizer_checks'][0]
        self.assertEqual(check['command_status'],0)
        report=check['private_reports'][0]
        self.assertEqual(Path(report['path']).read_text(),'hidden child report\n')
        self.assertEqual(report['sha256'],gate.digest(report['path']))
        self.assertIn(report,receipt['evidence'])

    def test_strict_sanitizer_environment_overrides_parent_and_retains_leaks(self):
        self.sanitizer_unit(
            'import json,os,pathlib\n'
            'env=dict(os.environ); options=dict(x.split("=",1) for x in env["UBSAN_OPTIONS"].split(":"))\n'
            'env["RUNTIME_MODE"]=oct(pathlib.Path(options["log_path"]).parent.stat().st_mode & 0o7777)\n'
            'pathlib.Path("unit-env.json").write_text(json.dumps(env))\n')
        with mock.patch.dict(os.environ,{'UBSAN_OPTIONS':'halt_on_error=0:print_stacktrace=0',
                                        'ASAN_OPTIONS':'detect_leaks=0'}):
            receipt=self.run_gate(sanitized=True)
        self.assertEqual(receipt['status'],'passed')
        environment=json.loads((self.root/'unit-env.json').read_text())
        options=dict(x.split('=',1) for x in environment['UBSAN_OPTIONS'].split(':'))
        self.assertEqual(options['halt_on_error'],'1')
        self.assertEqual(options['print_stacktrace'],'1')
        directory=Path(options['log_path']).parent
        self.assertEqual(str(directory),receipt['sanitizer_checks'][0]['collection_directory'])
        self.assertEqual(environment['RUNTIME_MODE'],oct(0o1733))
        self.assertEqual(directory.stat().st_mode & 0o777,0o700)
        self.assertEqual((self.root/'report/sanitizers/session_test').stat().st_mode & 0o777,0o700)
        self.assertIn('detect_leaks=1',environment['ASAN_OPTIONS'])
        self.assertTrue(all('detect_leaks=0' in c['environment']['ASAN_OPTIONS']
                            for c in receipt['sanitizer_checks'][1:]))

    def test_generic_runtime_error_text_is_not_a_sanitizer_report(self):
        self.sanitizer_unit('print("runtime error: expected application fixture text")\n')
        self.assertEqual(self.run_gate(sanitized=True)['status'],'passed')

    def test_nonzero_status_and_private_report_are_both_preserved(self):
        self.sanitizer_unit(
            'import os,pathlib,sys\n'
            'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
            'pathlib.Path(options["log_path"]+".1234").write_text("private report")\n'
            'sys.exit(7)\n')
        with self.assertRaises(RuntimeError):
            self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        self.assertEqual(receipt['sanitizer_checks'][0]['command_status'],7)
        self.assertTrue(receipt['sanitizer_checks'][0]['private_reports'])

    @unittest.skipUnless(hasattr(os,'geteuid') and os.geteuid()==0,'real UID drop requires root')
    def test_unprivileged_child_can_use_runtime_collector_without_listing(self):
        child=('import os,pathlib\n'
               'assert os.geteuid()==65534\n'
               'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
               'directory=pathlib.Path(options["log_path"]).parent\n'
               'assert os.access(directory,os.W_OK|os.X_OK)\n'
               'assert not os.access(directory,os.R_OK)\n'
               'print("permission-clean")\n')
        self.sanitizer_unit('import os,subprocess,sys\n'
            'r=subprocess.run([sys.executable,"-c",'+repr(child)+'],capture_output=True,'
            'preexec_fn=lambda:os.setuid(65534),check=True)\n'
            'assert r.stdout==b"permission-clean\\n"\n')
        self.assertEqual(self.run_gate(sanitized=True)['status'],'passed')

    @unittest.skipUnless(hasattr(os,'geteuid') and os.geteuid()==0,'real UID drop requires root')
    def test_unprivileged_captured_report_is_privately_archived(self):
        child=('import os,pathlib\n'
               'assert os.geteuid()==65534\n'
               'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
               'pathlib.Path(options["log_path"]+".nobody").write_text("unprivileged report")\n')
        self.sanitizer_unit('import os,subprocess,sys\n'
            'subprocess.run([sys.executable,"-c",'+repr(child)+'],capture_output=True,'
            'preexec_fn=lambda:os.setuid(65534),check=True)\n')
        with self.assertRaisesRegex(RuntimeError,'sanitizer diagnostic'):
            self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        check=receipt['sanitizer_checks'][0]
        self.assertEqual(check['command_status'],0)
        self.assertEqual(check['runtime_entries'][0]['uid'],65534)
        archived=Path(check['private_reports'][0]['path'])
        self.assertEqual(archived.read_text(),'unprivileged report')
        self.assertEqual(archived.stat().st_mode & 0o777,0o600)
        self.assertEqual(archived.parent.stat().st_mode & 0o777,0o700)
        self.assertEqual(Path(check['collection_directory']).stat().st_mode & 0o7777,0o700)

    def test_special_collection_entries_fail_without_following_or_blocking(self):
        self.sanitizer_unit(
            'import os,pathlib\n'
            'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
            'directory=pathlib.Path(options["log_path"]).parent\n'
            'os.mkfifo(directory/"fifo")\n'
            '(directory/"link").symlink_to("/etc/passwd")\n'
            '(directory/"subdirectory").mkdir()\n')
        with self.assertRaisesRegex(RuntimeError,'sanitizer diagnostic'):
            self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        check=receipt['sanitizer_checks'][0]
        self.assertEqual(len(check['runtime_entries']),3)
        self.assertEqual(len(check['diagnostics']),3)
        self.assertEqual(check['private_reports'],[])

    def test_archive_failure_keeps_runtime_location_and_failed_receipt(self):
        self.sanitizer_unit(
            'import os,pathlib\n'
            'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
            'pathlib.Path(options["log_path"]+".1234").write_text("retained runtime bytes")\n')
        with mock.patch.object(gate.shutil,'copyfileobj',side_effect=OSError('archive fixture failure')):
            with self.assertRaisesRegex(OSError,'archive fixture failure'):
                self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        collection=Path(receipt['sanitizer_collections'][0]['runtime_directory'])
        self.assertEqual((collection/'ubsan.1234').read_text(),'retained runtime bytes')
        self.assertEqual(collection.stat().st_mode & 0o7777,0o700)

    def test_timeout_keeps_collector_and_command_failure_evidence(self):
        self.sanitizer_unit(
            'import os,pathlib,time\n'
            'options=dict(x.split("=",1) for x in os.environ["UBSAN_OPTIONS"].split(":"))\n'
            'pathlib.Path(options["log_path"]+".1234").write_text("before timeout")\n'
            'time.sleep(30)\n')
        original=gate.Runner
        def short_deadline(root,env,diagnostic_timeout):
            return original(root,env=env,diagnostic_timeout=1)
        with mock.patch.object(gate,'Runner',side_effect=short_deadline):
            with self.assertRaises(RuntimeError):
                self.run_gate(sanitized=True)
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        check=receipt['sanitizer_checks'][0]
        self.assertNotEqual(check['command_status'],0)
        self.assertEqual(Path(check['private_reports'][0]['path']).read_text(),'before timeout')
        self.assertTrue(receipt['sanitizer_collections'])

    def test_failed_subtest_retains_metadata_before_cleanup_and_stops(self):
        (self.root/'tests/correctness.py').write_text(
            'import pathlib,tempfile,unittest\n'
            'class Failure(unittest.TestCase):\n'
            ' def setUp(self):\n'
            '  temp=tempfile.TemporaryDirectory();self.addCleanup(temp.cleanup)\n'
            '  self.root=pathlib.Path(temp.name);(self.root/"stamp").write_text("original")\n'
            ' def test_failure(self):\n'
            '  with self.subTest(case="retained"): self.assertEqual(1,2)\n'
            'unittest.main()\n')
        with self.assertRaises(RuntimeError):
            self.run_gate()
        report=self.root/'report'
        receipt=json.loads((report/'receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        self.assertEqual([g['name'] for g in receipt['groups']],['session_test'])
        copies=list((report/'failures').glob('*/fixture/stamp'))
        self.assertEqual(len(copies),1)
        self.assertEqual(copies[0].read_text(),'original')
        metadata=json.loads((copies[0].parent.parent/'original-metadata.json').read_text())
        self.assertIn('mtime_ns',metadata['stamp'])
        self.assertTrue(receipt['evidence'])

    def test_source_change_blocks_even_when_all_commands_succeed(self):
        (self.root/'tests/correctness.py').write_text(
            'from pathlib import Path\nPath("src/probe.cc").write_text("changed")\n')
        with self.assertRaisesRegex(RuntimeError,'source or binary changed'):
            self.run_gate()
        receipt=json.loads((self.root/'report/receipt.json').read_text())
        self.assertEqual(receipt['status'],'failed')
        self.assertEqual(receipt['resource_totals']['incomplete_commands'],0)

    def test_failed_local_temporary_subtest_retains_fixture(self):
        (self.root/'tests/correctness.py').write_text(
            'from pathlib import Path\nimport tempfile,unittest\n'
            'class Failure(unittest.TestCase):\n'
            ' def test_failure(self):\n'
            '  with self.subTest(case="local"), tempfile.TemporaryDirectory() as tmp:\n'
            '   root=Path(tmp);(root/"stamp").write_text("retained")\n'
            '   self.assertEqual(1,2)\n'
            'unittest.main()\n')
        with self.assertRaises(RuntimeError):
            self.run_gate()
        copies=list((self.root/'report/failures').glob('*/fixture/stamp'))
        self.assertEqual(len(copies),1)
        self.assertEqual(copies[0].read_text(),'retained')

    def test_directory_method_does_not_hide_root_fixture(self):
        (self.root/'tests/correctness.py').write_text(
            'from pathlib import Path\nimport tempfile,unittest\n'
            'class Failure(unittest.TestCase):\n'
            ' def setUp(self):\n'
            '  temp=tempfile.TemporaryDirectory();self.addCleanup(temp.cleanup)\n'
            '  self.root=Path(temp.name);self.source=self.root/"source"\n'
            '  self.source.mkdir();(self.source/"stamp").write_text("retained")\n'
            '  Path("fixture-location").write_text(str(self.root))\n'
            ' def directory(self):\n'
            '  raise AssertionError("reporter must not call fixture methods")\n'
            ' def test_failure(self): self.assertEqual(1,2)\n'
            'unittest.main()\n')
        with self.assertRaises(RuntimeError):
            self.run_gate()
        copies=list((self.root/'report/failures').glob('*/fixture/source/stamp'))
        self.assertEqual(len(copies),1)
        self.assertEqual(copies[0].read_text(),'retained')
        self.assertFalse(Path((self.root/'fixture-location').read_text()).exists())

    def test_root_method_falls_back_to_traceback_temporary_fixture(self):
        (self.root/'tests/correctness.py').write_text(
            'from pathlib import Path\nimport tempfile,unittest\n'
            'class Failure(unittest.TestCase):\n'
            ' def setUp(self):\n'
            '  temp=tempfile.TemporaryDirectory();self.addCleanup(temp.cleanup)\n'
            '  self.source=Path(temp.name);self.directory=""\n'
            '  Path("fixture-location").write_text(str(self.source))\n'
            ' def root(self):\n'
            '  raise AssertionError("reporter must not call fixture methods")\n'
            ' def test_failure(self):\n'
            '  root=self.source;(root/"stamp").write_text("retained")\n'
            '  self.assertEqual(1,2)\n'
            'unittest.main()\n')
        with self.assertRaises(RuntimeError):
            self.run_gate()
        copies=list((self.root/'report/failures').glob('*/fixture/stamp'))
        self.assertEqual(len(copies),1)
        self.assertEqual(copies[0].read_text(),'retained')
        self.assertFalse(Path((self.root/'fixture-location').read_text()).exists())


if __name__=='__main__':
    unittest.main()

#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Run the portable or sanitizer gate, preserving first-failure workspaces."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile

from campaign_measure import (CommandFailed, MeasurementLock, Runner, atomic_json, audit_command_journal, digest,
                              require_local_path, resource_ledger)

UNITS = ('session', 'ready_queue', 'timeutil', 'find', 'ninja', 'strutil', 'load_limit')
NORMAL = ('version_generator', 'architecture', 'correctness', 'generated_recipe_reads',
          'graph_optimizations', 'make_compat_regressions', 'portage', 'manager',
          'manager_terminal', 'load_limits', 'portage_validation', 'cross_version_cache',
          'ninja_benchmark', 'workspace', 'ninja_jobserver', 'release_packaging',
          'campaign_measure', 'campaign_adapters', 'campaign', 'campaign_gate',
          'pinned_recipes', 'recipe_exports', 'shell_export_regeneration',
          'evaluation_dictionary', 'vpath_resolution', 'profile_build',
          'incremental_emission', 'recipe_preparation', 'selection_queries', 'regression')
SANITIZED = ('architecture', 'portage', 'load_limits', 'correctness',
             'generated_recipe_reads', 'graph_optimizations', 'workspace',
             'ninja_jobserver', 'make_compat_regressions', 'pinned_recipes', 'recipe_exports',
             'shell_export_regeneration', 'evaluation_dictionary', 'vpath_resolution',
             'incremental_emission', 'recipe_preparation', 'selection_queries')

# Reporter only: preserve the live fixture before unittest cleanup, without
# changing an assertion, dependency or timestamp. Subtest failures need their
# own hook because unittest does not route them through addFailure.
REPORTER = r'''
import json, os, pathlib, runpy, shutil, stat, sys, tempfile, unittest
script=pathlib.Path(sys.argv[1]); evidence=pathlib.Path(sys.argv[2])
base=unittest.TextTestResult
active={}
def fixture_path(value):
 if not isinstance(value,(str,os.PathLike)): return None
 if isinstance(value,str) and not value: return None
 try: return pathlib.Path(value)
 except TypeError: return None
class Retained(base):
 def startTest(self,test):
  active.update(result=self,test=test)
  super().startTest(test)
 def stopTest(self,test):
  active.clear()
  super().stopTest(test)
 def capture(self,test,error,root=None):
  try:
   root=fixture_path(root)
   if root is None:
    for name in ('directory','root'):
     candidate=fixture_path(getattr(test,name,None))
     if candidate is not None:
      root=candidate;break
   if root is None:
    trace=error[2]
    while trace is not None:
     for name in ('root','directory'):
      candidate=fixture_path(trace.tb_frame.f_locals.get(name))
      if candidate is not None:
       candidate=candidate.absolute()
       if candidate!=pathlib.Path(tempfile.gettempdir()) and candidate.is_relative_to(pathlib.Path(tempfile.gettempdir())):
        root=candidate;break
     if root is not None: break
     trace=trace.tb_next
   if root is None: return
   root=pathlib.Path(root)
   if root.is_symlink() or not root.is_dir(): return
   if evidence.absolute().is_relative_to(root.absolute()): return
   retained=getattr(self,'retained',set())
   if str(root.absolute()) in retained: return
   self.retained=retained
   target=evidence/(test.id().replace('/','_')+'-'+str(len(retained)))
   target.mkdir(parents=True,exist_ok=False)
   metadata={}
   for path in root.rglob('*'):
    item=path.lstat()
    metadata[str(path.relative_to(root))]={'mode':item.st_mode,'inode':item.st_ino,'size':item.st_size,'mtime_ns':item.st_mtime_ns,'ctime_ns':item.st_ctime_ns}
   (target/'original-metadata.json').write_text(json.dumps(metadata,indent=2))
   def skip(folder,names):
    return [name for name in names if not (stat.S_ISREG((pathlib.Path(folder)/name).lstat().st_mode) or stat.S_ISDIR((pathlib.Path(folder)/name).lstat().st_mode) or (pathlib.Path(folder)/name).is_symlink())]
   shutil.copytree(root,target/'fixture',symlinks=True,ignore=skip)
   retained.add(str(root.absolute()))
  except Exception as error:
   print('Failure evidence capture:',repr(error),file=sys.stderr)
 def addFailure(self,test,error):
  self.capture(test,error); super().addFailure(test,error)
 def addError(self,test,error):
  self.capture(test,error); super().addError(test,error)
 def addSubTest(self,test,subtest,error):
  if error is not None: self.capture(test,error)
  super().addSubTest(test,subtest,error)
original_exit=tempfile.TemporaryDirectory.__exit__
def exit_temporary(self,kind,value,trace):
 if kind is not None and active:
  active['result'].capture(active['test'],(kind,value,trace),pathlib.Path(self.name))
 return original_exit(self,kind,value,trace)
tempfile.TemporaryDirectory.__exit__=exit_temporary
unittest.TextTestRunner.resultclass=Retained
original_run=unittest.TextTestRunner.run
def run(self,test):
 self.failfast=True
 return original_run(self,test)
unittest.TextTestRunner.run=run
sys.argv=[str(script)];sys.path.insert(0,str(script.parent))
runpy.run_path(str(script),run_name='__main__')
'''


def source_hashes(root):
    paths = [root/'build.ninja', *sorted((root/'src').glob('*'))]
    return {str(p.relative_to(root)):digest(p) for p in paths if p.is_file()}


SANITIZER_DIAGNOSTIC = re.compile(
    r'^(?:==\d+==)?(?:(?:ERROR|WARNING|SUMMARY): )?'
    r'(?:AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer):'
    r'|^(?:==\d+==)?LeakSanitizer has encountered a fatal error'
    r'|^Sanitizer CHECK failed:'
    r'|^[^\n]+:\d+:\d+: runtime error:'
    r'|^[^\n]*\.(?:c|cc|cpp|cxx|h|hh|hpp|hxx|C|m|mm):\d+(?::\d+)?: runtime error:',
    re.MULTILINE)


def sanitizer_environment(report, name, detect_leaks):
    directory=(report/'sanitizers'/name).resolve()
    directory.parent.mkdir(mode=0o700,exist_ok=True)
    directory.mkdir(mode=0o700)
    # The runtime may genuinely drop UID. It needs write/search access without
    # access to the private archive or a listing of other runtime reports.
    collection=Path(tempfile.mkdtemp(prefix='openmktr-sanitizer-'+name+'-',dir='/tmp'))
    collection.chmod(0o1733)
    return directory, collection, {
        'ASAN_OPTIONS':f'detect_leaks={detect_leaks}:halt_on_error=1:log_path={collection}/asan',
        'UBSAN_OPTIONS':f'halt_on_error=1:print_stacktrace=1:log_path={collection}/ubsan',
        'LSAN_OPTIONS':f'log_path={collection}/lsan',
    }


def sanitizer_evidence(name, record, directory, collection, environment):
    # Runner has reaped/terminated the command group before returning/raising.
    # Seal the collection before inspecting entries or archiving their bytes.
    collection.chmod(0o700)
    log=Path(record['log']) if record is not None else None
    log_evidence=({'path':str(log),'sha256':digest(log),'bytes':log.stat().st_size}
                  if log is not None else None)
    text=log.read_text(errors='replace') if log is not None else ''
    diagnostics=[{'kind':'command-log','path':str(log),
                  'line':text[:match.start()].count('\n')+1}
                 for match in SANITIZER_DIAGNOSTIC.finditer(text)]
    reports=[]; metadata=[]
    # A private runtime report remains evidence even when a test captures and
    # discards its child's stderr or handles the child's failing exit status.
    for path in sorted(collection.iterdir()):
        item=path.lstat()
        entry={'path':str(path),'mode':item.st_mode,'uid':item.st_uid,'gid':item.st_gid,
               'inode':item.st_ino,'bytes':item.st_size,'mtime_ns':item.st_mtime_ns}
        metadata.append(entry)
        if not stat.S_ISREG(item.st_mode):
            diagnostics.append({'kind':'unexpected-private-entry','path':str(path)})
            continue
        # Do not follow a substituted symlink or block on a substituted FIFO.
        fd=os.open(path,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK)
        with os.fdopen(fd,'rb') as source:
            if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
                raise RuntimeError('sanitizer report is no longer a regular file: '+str(path))
            target=directory/path.name
            output=os.open(target,os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600)
            with os.fdopen(output,'wb') as destination:
                shutil.copyfileobj(source,destination)
        reports.append({'path':str(target),'sha256':digest(target),'bytes':target.stat().st_size,
                        'runtime_path':str(path)})
        diagnostics.append({'kind':'private-report','path':str(path)})
    return {'name':name,'command_status':record['status'] if record is not None else None,
            'environment':environment,'command_log':log_evidence,'private_reports':reports,
            'diagnostics':diagnostics,'collection_directory':str(collection),
            'runtime_collection_mode':0o1733,'sealed_collection_mode':0o700,
            'archive_directory':str(directory),'runtime_entries':metadata,
            'runtime_metadata_sha256':hashlib.sha256(json.dumps(metadata,sort_keys=True).encode()).hexdigest(),
            'hash_scope':'regular archived report payloads; runtime entry metadata separately hashed; special entries never opened'}


def run_gate(source, binary, report, sanitized=False, only=None):
    require_local_path(report)
    report.mkdir(parents=True,exist_ok=False)
    before = source_hashes(source)
    environment = dict(os.environ, OMKTR_BINARY=str(binary), LC_ALL='C', TZ='UTC')
    environment.pop('OMKTR_TEST_GRAPH_FEATURES',None)
    feature_env = {'OMKTR_TEST_GRAPH_FEATURES':'recursive,monitor,depfiles,statement_replay,pinned_recipes'}
    runner = Runner(report, env=environment, diagnostic_timeout=900)
    receipt = {'schema':1, 'kind':'sanitizer' if sanitized else 'portable',
               'candidate_sha256':digest(binary), 'source_sha256':before,
               'status':'incomplete', 'groups':[], 'evidence':[]}
    suites = []
    for unit in UNITS:
        path = source/'out'/('sanitized' if sanitized else '')/(unit+'_test')
        options = {'ASAN_OPTIONS':'detect_leaks=1' if unit=='session' else 'detect_leaks=0'} if sanitized else {}
        suites.append((unit+'_test',[str(path)],options))
    for name in SANITIZED if sanitized else NORMAL:
        suites.append((name,[sys.executable,'-c',REPORTER,str(source/'tests'/(name+'.py')),
                             str(report/'failures')], {'ASAN_OPTIONS':'detect_leaks=0'} if sanitized else {}))
    suites.append(('correctness-features',
        [sys.executable,'-c',REPORTER,str(source/'tests/correctness.py'),str(report/'failures')],
        {**feature_env,**({'ASAN_OPTIONS':'detect_leaks=0'} if sanitized else {})}))
    if not sanitized:
        suites += [('regression-features',
            [sys.executable,'-c',REPORTER,str(source/'tests/regression.py'),str(report/'failures')],
            feature_env),
            ('include-dump',['sh','testcase/dump/run.sh'],{})]
    receipt['expected_groups']=[name for name,_,_ in suites]
    receipt['complete_gate']=only is None
    if only is not None:
        missing=set(only)-set(receipt['expected_groups'])
        if missing or not only:
            raise ValueError('unknown or empty focused gate selection: '+str(sorted(missing)))
        suites=[item for item in suites if item[0] in only]
    receipt['selected_groups']=[name for name,_,_ in suites]
    try:
        for _,argv,_ in suites:
            if len(argv)>2 and argv[1]=='-c':
                required=Path(argv[3])
            elif argv[0]=='sh':
                if not shutil.which('sh',path=environment.get('PATH',os.defpath)):
                    raise RuntimeError('POSIX shell is unavailable')
                required=source/argv[1]
            else:
                required=Path(argv[0])
            if not required.is_file():
                raise RuntimeError('required gate input is unavailable: '+str(required))
        for name,argv,extra in suites:
            print(json.dumps({'event':'gate-start','group':name}),flush=True)
            directory=collection=None
            if sanitized:
                directory,collection,strict=sanitizer_environment(report,name,1 if name=='session_test' else 0)
                extra={**extra,**strict}
                receipt.setdefault('sanitizer_collections',[]).append(
                    {'name':name,'runtime_directory':str(collection),'archive_directory':str(directory)})
                atomic_json(report/'receipt.json',receipt)
            record=None
            try:
                record=runner(argv,source,{**environment,**extra},'sanitizer' if sanitized else 'validation')
            except CommandFailed as error:
                record=error.record
                raise
            finally:
                if sanitized:
                    check=sanitizer_evidence(name,record,directory,collection,extra)
                    receipt.setdefault('sanitizer_checks',[]).append(check)
            if sanitized and check['diagnostics']:
                raise RuntimeError('sanitizer diagnostic in gate group: '+name)
            receipt['groups'].append({'name':name,'record':record})
            atomic_json(report/'receipt.json',receipt)
            print(json.dumps({'event':'gate-passed','group':name,'seconds':record['seconds']}),flush=True)
        if before!=source_hashes(source) or digest(binary)!=receipt['candidate_sha256']:
            raise RuntimeError('gate source or binary changed during validation')
        audit=audit_command_journal(report/'commands.jsonl')
        if not audit['valid'] or len(receipt['groups'])!=len(suites):
            raise RuntimeError('incomplete gate command evidence')
        receipt['status']='passed' if only is None else 'partial'
    except BaseException as error:
        receipt.update(status='failed',failure={'type':type(error).__name__,'error':str(error)})
        raise
    finally:
        receipt['resource_totals']=resource_ledger([report/'commands.jsonl'])
        journal=report/'commands.jsonl'
        receipt['evidence']=([{'path':str(journal),'sha256':digest(journal)}] if journal.is_file() else [])
        for check in receipt.get('sanitizer_checks',[]):
            receipt['evidence'] += ([check['command_log']] if check['command_log'] else [])+check['private_reports']
        atomic_json(report/'receipt.json',receipt)
    return receipt


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root',type=Path,default=Path(__file__).resolve().parents[1])
    parser.add_argument('--binary',type=Path,required=True)
    parser.add_argument('--report',type=Path,required=True)
    parser.add_argument('--sanitized',action='store_true')
    parser.add_argument('--only',nargs='+',help='focused checks; receipt cannot claim a complete gate')
    parser.add_argument('--lock-path',type=Path,default=Path('/control/measurement.lock'))
    args=parser.parse_args()
    require_local_path(args.lock_path.absolute())
    with MeasurementLock(path=args.lock_path):
        run_gate(args.source_root.resolve(),args.binary.resolve(),args.report.absolute(),args.sanitized,args.only)

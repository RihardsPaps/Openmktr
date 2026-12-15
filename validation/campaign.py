#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Local, resumable Aggressive performance campaign. Evidence fails closed."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import resource
import shutil
import subprocess
import sys

from campaign_adapters import Adapter, SCENARIOS
from campaign_measure import (MeasurementLock, Runner, append_jsonl, atomic_json,
                              audit_command_journal, digest, evict_linux_caches, elapsed_clock,
                              paired_summary, preflight, require_local_path,
                              resource_ledger)

HERE = Path(__file__).resolve().parent
PROJECTS = ('ffmpeg', 'linux', 'libreoffice', 'gcc', 'uboot', 'buildroot')
PHASES = (('ffmpeg', 'linux'), ('libreoffice',), ('gcc',), ('uboot', 'buildroot'))
JOBS = {p: (8, 16, 24) if p in ('ffmpeg', 'linux') else (24,) for p in PROJECTS}


def read_jsonl(path):
    if not path.exists():
        return []
    # A truncated final line is evidence of interruption, never silently ignored.
    return [json.loads(line) for line in path.read_text().splitlines()]


def load_config(path):
    config = json.loads(path.read_text())
    if config.get('schema') != 1:
        raise ValueError('campaign config requires schema 1')
    for name in ('root', 'archives', 'candidate', 'make', 'lock_path'):
        if not Path(config[name]).is_absolute():
            raise ValueError(name + ' must be absolute')
    if config.get('candidate_options', ['--graph_optimizations=aggressive']) != ['--graph_optimizations=aggressive']:
        raise ValueError('official command permits only the Aggressive profile')
    return config


def complete_final(report, applicability):
    if not accepted_cells(report, applicability):
        return False
    expected = set(expected_cells(PROJECTS, applicability=applicability))
    cells = report.get('cells', [])
    observed = [tuple(c.get(k) for k in ('project','jobs','scenario')) for c in cells]
    samples = report.get('spec',{}).get('samples',7)
    return (report.get('final') is True and report.get('tier')=='qualify' and
            report.get('spec',{}).get('final') is True and
            len(observed)==len(expected) and
            isinstance(samples,int) and not isinstance(samples,bool) and samples>=7 and
            set(observed)==expected and all(
                c.get('parity_passed') is True and c.get('pairs')==samples and
                isinstance(c.get('ratio_upper_95'),(int,float)) and
                not isinstance(c['ratio_upper_95'],bool) and
                math.isfinite(c['ratio_upper_95']) and 0<c['ratio_upper_95']<=1 for c in cells))


def identity(config):
    result = {'schema': 1, 'config': config, 'files': {}, 'tools': {},
              'platform': [os.uname().sysname,os.uname().release,os.uname().version,os.uname().machine],
              'affinity': sorted(os.sched_getaffinity(0))}
    for path in (Path(__file__), HERE/'campaign_adapters.py', HERE/'campaign_measure.py',
                 HERE/'dependency-campaign.json',HERE/'libreoffice-benchmark-results.json'):
        result['files'][path.name] = digest(path)
    path_env = config.get('environment', {}).get('PATH', os.environ.get('PATH', os.defpath))
    for name, command in {'candidate':config['candidate'], 'make':config['make'],
                          'cc':config.get('cc','clang'), 'cxx':config.get('cxx','clang++'),
                          'ninja':config.get('ninja','ninja'), 'python':sys.executable,
                          'shell':'/bin/sh'}.items():
        executable = shutil.which(command, path=path_env)
        if not executable:
            raise ValueError('missing tool: ' + command)
        version = (subprocess.check_output([executable, '--version'], text=True)
                   if name!='shell' else 'POSIX shell: identity by executable hash')
        result['tools'][name] = {'path':executable, 'sha256':digest(Path(executable)), 'version':version}
    if 'GNU Make 4.4.1\n' not in result['tools']['make']['version']:
        raise ValueError('external baseline must be GNU Make 4.4.1')
    manifest = json.loads((HERE/'dependency-campaign.json').read_text())
    result['releases'] = {}
    for item in manifest['components']:
        if item['id'] in PROJECTS:
            archive = Path(config['archives'])/item['archive']
            result['releases'][item['id']] = {**item, 'available':archive.is_file()}
            if archive.is_file() and digest(archive) != item['sha256']:
                raise ValueError('archive hash mismatch: '+item['id'])
    result['environment'] = {p:Adapter(p,config,Path(config['root'])/'identity'/p,None).environment()
                             for p in PROJECTS}
    result['applicability'] = adapter_applicability(config)
    status=Path('/proc/self/status').read_text().splitlines()
    result['execution_context']={
        'uid':os.getuid(),'gid':os.getgid(),
        'stack_limit':list(resource.getrlimit(resource.RLIMIT_STACK)),
        'security':{line.split(':',1)[0]:line.split(':',1)[1].strip() for line in status
                    if line.startswith(('CapEff:','CapBnd:','NoNewPrivs:','Seccomp:'))}}
    result['receipts'] = {}
    for kind in ('correctness','review'):
        if config.get(kind+'_receipt'):
            result['receipts'][kind] = digest(Path(config[kind+'_receipt']))
    result['sha256'] = hashlib.sha256(json.dumps(result, sort_keys=True).encode()).hexdigest()
    return result


def validate_applicability(declarations):
    """Require an explicit, complete adapter declaration, never infer a skip."""
    if not isinstance(declarations, dict) or set(declarations) != {*PROJECTS, 'synthetic'}:
        raise ValueError('missing or incomplete adapter applicability declaration')
    for project, declaration in declarations.items():
        if (not isinstance(declaration, dict) or set(declaration) != {'scenarios', 'inapplicable'} or
                declaration['scenarios'] != list(SCENARIOS)):
            raise ValueError('adapter must account for every scenario: ' + project)
        excluded = declaration['inapplicable']
        if (not isinstance(excluded, dict) or not set(excluded) <= set(SCENARIOS) or
                any(not isinstance(reason, str) or not reason.strip() for reason in excluded.values())):
            raise ValueError('inapplicable scenarios require an explicit adapter reason: ' + project)
        if set(excluded) == set(SCENARIOS):
            raise ValueError('an entire project cannot be declared inapplicable: ' + project)


def adapter_applicability(config):
    declarations = {}
    for project in (*PROJECTS, 'synthetic'):
        capability = Adapter(project, config, Path(config['root'])/'identity'/project, None).capabilities()
        if capability.get('project') != project:
            raise ValueError('adapter applicability project mismatch')
        declarations[project] = {'scenarios': capability.get('scenarios'),
                                 'inapplicable': capability.get('inapplicable', {})}
    validate_applicability(declarations)
    return declarations


def expected_cells(projects, jobs=None, scenarios=None, *, applicability):
    validate_applicability(applicability)
    if any(p not in applicability for p in projects) or any(s not in SCENARIOS for s in (scenarios or ())):
        raise ValueError('unknown project or scenario in campaign matrix')
    return [(p,j,s) for p in projects for j in (jobs or JOBS[p])
            for s in (scenarios or SCENARIOS) if s not in applicability[p]['inapplicable']]


def spec_digest(spec):
    return hashlib.sha256(json.dumps(spec,sort_keys=True).encode()).hexdigest()


def check_frozen(run,spec,ident):
    validate_applicability(ident.get('applicability'))
    if spec.get('applicability') != ident['applicability']:
        raise ValueError('frozen adapter applicability differs from current identity')
    frozen = json.loads((run/'cohort-start.json').read_text())
    if frozen != {'identity_sha256':ident['sha256'],'spec_sha256':spec_digest(spec)}:
        raise ValueError('frozen cohort specification or identity changed')


def check_immutable(ident):
    for name in ('candidate','make','ninja'):
        tool=ident.get('tools',{}).get(name,{})
        if tool.get('path') and digest(Path(tool['path']))!=tool['sha256']:
            raise ValueError('campaign executable changed: '+name)
    for name,expected in ident.get('files',{}).items():
        if digest(HERE/name)!=expected:
            raise ValueError('campaign harness changed: '+name)


def accepted_cells(report, applicability):
    try:
        allowed = set(expected_cells(PROJECTS, applicability=applicability))
    except ValueError:
        return False
    samples = report.get('spec',{}).get('samples')
    cells = report.get('cells',[])
    keys = [tuple(c.get(k) for k in ('project','jobs','scenario')) for c in cells]
    expected = [tuple(c) for c in report.get('spec',{}).get('cells',[])]
    return (report.get('qualification_passed') is True and not report.get('failure') and
        report.get('spec',{}).get('applicability') == applicability and
        report.get('tier')=='qualify' and report.get('spec',{}).get('tier')=='qualify' and
        report.get('command_audit',{}).get('valid') is True and not report.get('errors') and
        isinstance(samples,int) and not isinstance(samples,bool) and samples>=7 and
        report.get('spec',{}).get('warmups')==2 and len(keys)==len(set(keys)) and
        report.get('completed_rows')==len(keys)*2*(samples+2) and
        bool(keys) and set(keys)==set(expected) and set(keys) <= allowed and all(
            c.get('pairs')==samples and c.get('parity_passed') is True and
            isinstance(c.get('ratio_upper_95'),(int,float)) and
            not isinstance(c['ratio_upper_95'],bool) and math.isfinite(c['ratio_upper_95']) and
            0<c['ratio_upper_95']<=1 for c in cells))


def cell_key(row):
    return tuple(row[k] for k in ('project','jobs','scenario','sample','variant','warmup'))


def diagnostic_budget(spec, variant, references, configured):
    if spec['tier']=='qualify':
        return None
    if variant!='candidate' or not references:
        return configured
    # Only diagnostic runs may stop for an obvious slowdown. A complete GNU
    # arm supplies the reference; retain every timeout as incomplete evidence.
    budget=max(5.0,4*references[-1]['seconds'])
    return min(configured,budget) if configured is not None else budget


def phase_gate(root, selected, ident):
    applicability = ident.get('applicability')
    validate_applicability(applicability)
    receipts = []
    for report in (root/'runs').glob('*/report.json'):
        data = json.loads(report.read_text())
        if (data.get('identity_sha256') == ident['sha256'] and data.get('tier') == 'qualify'
                and accepted_cells(data, applicability)):
            check_frozen(report.parent,data['spec'],ident)
            receipts.extend(c for c in data.get('cells',[]) if c.get('parity_passed'))
    qualified = {p for p in PROJECTS if all(any(
        tuple(c.get(k) for k in ('project','jobs','scenario')) == cell for c in receipts)
        for cell in expected_cells([p], applicability=applicability))}
    for index, phase in enumerate(PHASES):
        if set(selected) & set(phase):
            required = set(p for prior in PHASES[:index] for p in prior)
            if not required <= qualified:
                raise ValueError('earlier project phase unqualified: '+', '.join(sorted(required-qualified)))


def check_receipts(config, ident):
    """Qualification requires independent correctness/review evidence on this binary."""
    candidate = ident['tools']['candidate']['sha256']
    for kind in ('correctness', 'review'):
        path = config.get(kind+'_receipt')
        if not path:
            raise ValueError('qualification requires '+kind+'_receipt')
        receipt = json.loads(Path(path).read_text())
        if receipt.get('candidate_sha256') != candidate or receipt.get('status') != 'passed':
            raise ValueError(kind+' receipt is missing, failed or belongs to another binary')
        if not receipt.get('evidence'):
            raise ValueError(kind+' receipt has no evidence references')
        for evidence in receipt['evidence']:
            if not isinstance(evidence,dict) or not evidence.get('path') or not evidence.get('sha256'):
                raise ValueError(kind+' evidence requires path and sha256')
            path = Path(evidence['path'])
            if not path.is_absolute() or not path.is_file() or digest(path)!=evidence['sha256']:
                raise ValueError(kind+' evidence file missing or changed')


def make_report(run, spec, ident):
    check_frozen(run,spec,ident)
    check_immutable(ident)
    rows = read_jsonl(run/'samples.jsonl')
    summary = paired_summary(rows, spec['cells'], spec['samples'],warmups=spec['warmups'])
    journal = audit_command_journal(run/'commands.jsonl')
    report = {**summary, 'schema':1, 'tier':spec['tier'], 'final':spec.get('final',False),
              'identity_sha256':ident['sha256'], 'spec':spec,
              'completed_rows':len(rows), 'command_audit':journal, 'qualification_passed':False,
              'diagnostic_completed':False,'resource_totals':resource_ledger([run/'commands.jsonl'])}
    report['qualification_passed'] = (spec['tier']=='qualify' and
        summary['qualification_passed'] and journal['valid'] and
        len(rows)==len(spec['cells'])*2*(spec['samples']+spec['warmups']))
    report['diagnostic_completed'] = (spec['tier']!='qualify' and journal['valid'] and
        len(rows)==len(spec['cells'])*2*(spec['samples']+spec['warmups']))
    if (run/'failure.json').exists():
        report['failure'] = json.loads((run/'failure.json').read_text())
        report['qualification_passed'] = False
        report['diagnostic_completed'] = False
    atomic_json(run/'report.json', report)
    return report


def execute(config, run, spec, ident, resume=False):
    runner = Runner(run, env=config.get('environment'),
                    diagnostic_timeout=config.get('diagnostic_timeout') if spec['tier']!='qualify' else None)
    rows = read_jsonl(run/'samples.jsonl')
    done = {cell_key(r) for r in rows}
    if len(done) != len(rows):
        raise ValueError('duplicate sample identities in journal')
    if resume and (run/'failure.json').exists():
        raise ValueError('failed cohort cannot resume; preserve it and start a new diagnostic')
    adapters, states = {}, {}
    try:
        # Probe the required capability before any expensive seed build.
        # This runs while holding the exclusive cache/measurement lane.
        if any(cell[2]=='cold-noop' for cell in spec['cells']):
            evict_linux_caches()
        for project,jobs,scenario in spec['cells']:
            phase_gate(Path(config['root']), [project], ident)
            key = (project,jobs)
            if key not in adapters:
                adapter = adapters[key] = Adapter(project, config, run/'work'/project, runner)
                for variant in ('baseline','candidate'):
                    if resume:
                        state = adapter.load(variant,jobs)
                    else:
                        state = adapter.prepare(variant,jobs)
                        before = adapter.snapshot(state)
                        with adapter.observe(state,'clean'):
                            for command in adapter.commands(state,variant,jobs,'clean'):
                                runner(command, state['cwd'], state['env'], 'preparation')
                        evidence = adapter.verify(state,before,'clean')
                        adapter.checkpoint(state)
                        atomic_json(run/f'{project}-{jobs}-{variant}-seed.json', evidence)
                    states[(project,jobs,variant)] = state
            adapter = adapters[key]
            for sample in range(spec['warmups']+spec['samples']):
                warmup = sample < spec['warmups']
                order = ('baseline','candidate') if sample%2==0 else ('candidate','baseline')
                pair = {}
                for variant in order:
                    row = dict(project=project,jobs=jobs,scenario=scenario,sample=sample,
                               variant=variant,warmup=warmup)
                    if cell_key(row) in done:
                        pair[variant] = next(r for r in rows if cell_key(r)==cell_key(row))
                        continue
                    state = states[(project,jobs,variant)]
                    adapter.restore(state)
                    # Copy-based restoration changes inode proofs. Re-establish
                    # ordinary valid graph state before an incremental edit or
                    # cache eviction; never modify individual private caches.
                    if scenario not in ('clean','end-to-end'):
                        stable_before = adapter.snapshot(state)
                        for command in adapter.commands(state,variant,jobs,'warm-noop'):
                            runner(command,state['cwd'],state['env'],'warmup')
                        # GCC's forced comparison changes stage markers and
                        # directories. Keep stabilization readiness read-only;
                        # full comparison/smokes run after the timed sample.
                        if project=='gcc':
                            row['stabilization']=adapter.gcc_stabilization_verify(state,stable_before)
                        else:
                            adapter.verify(state,stable_before,'warm-noop')
                    before = adapter.snapshot(state)
                    measurements = []
                    references=[r for r in rows if r['project']==project and r['jobs']==jobs and
                                r['scenario']==scenario and r['variant']=='baseline' and r['status']==0]
                    budget=diagnostic_budget(spec,variant,references,config.get('diagnostic_timeout'))
                    # Identical experiments across pairs allow valid oracle
                    # receipts to be reused. Repeated sequences edit three
                    # times lazily, with an invocation between each change.
                    end_to_end = 0
                    for commands in adapter.steps(state,scenario,iteration=0):
                        if scenario=='cold-noop':
                            evict_linux_caches()
                        start = elapsed_clock()
                        with adapter.observe(state,scenario):
                            for command in commands:
                                runner.diagnostic_timeout=(max(.001,budget-sum(m['seconds'] for m in measurements))
                                                           if budget is not None else None)
                                measurements.append(runner(command,state['cwd'],state['env'],spec['tier']))
                        end_to_end += elapsed_clock()-start
                    runner.diagnostic_timeout=(config.get('diagnostic_timeout') if spec['tier']!='qualify' else None)
                    evidence = adapter.verify(state,before,scenario)
                    evidence['configuration'] = adapter.configuration(state)
                    if spec['tier'] in ('verify','qualify'):
                        oracle = adapter.oracle(state,scenario)
                        evidence['oracle'] = oracle
                        if oracle.get('passed') is True:
                            evidence['qualification_blockers'] = [b for b in evidence.get('qualification_blockers',[])
                                if b!='clean mutated GNU oracle comparison not yet collected']
                    blockers = evidence.get('qualification_blockers', [])
                    row.update(status=0,seconds=sum(r['seconds'] for r in measurements),
                               invocation_elapsed_seconds=end_to_end, verified=not blockers,
                               evidence=evidence,commands=measurements,
                               contaminated=any(r.get('contaminated') for r in measurements))
                    if blockers and spec['tier']=='qualify':
                        raise RuntimeError('qualification verification incomplete: '+str(blockers))
                    append_jsonl(run/'samples.jsonl',row)
                    rows.append(row)
                    done.add(cell_key(row))
                    pair[variant] = row
                    atomic_json(run/'checkpoint.json',{'identity_sha256':ident['sha256'],
                                'completed_rows':len(rows),'last':row})
                    print(json.dumps({**{k:row[k] for k in ('project','jobs','scenario','sample','variant','seconds','verified')},
                                      'event':'sample-complete'}),flush=True)
                if pair['baseline']['evidence']['artifacts'] != pair['candidate']['evidence']['artifacts']:
                    raise RuntimeError('unexplained paired artifact mismatch')
                if (pair['baseline']['evidence']['configuration']['comparison'] !=
                        pair['candidate']['evidence']['configuration']['comparison']):
                    raise RuntimeError('paired configurations differ')
                required = set(pair['baseline']['evidence'].get('changed_objects',[]))
                observed = set(pair['candidate']['evidence'].get('changed_objects',[]))
                if required!=observed:
                    raise RuntimeError('rebuilt object sets differ: '+str({
                        'missed':sorted(required-observed),'unnecessary':sorted(observed-required)}))
                make_report(run,spec,ident)
    except BaseException as error:
        atomic_json(run/'failure.json',{'type':type(error).__name__,'error':str(error),
                                       'completed_rows':len(rows)})
        make_report(run,spec,ident)
        raise
    return make_report(run,spec,ident)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('operation',choices=('preflight','screen','verify','qualify','resume','report'))
    parser.add_argument('--config',type=Path,required=True)
    parser.add_argument('--run-id')
    parser.add_argument('--project',nargs='+',choices=(*PROJECTS,'synthetic'))
    parser.add_argument('--scenario',nargs='+',choices=SCENARIOS)
    parser.add_argument('--jobs',nargs='+',type=int)
    parser.add_argument('--samples',type=int)
    parser.add_argument('--final',action='store_true')
    args = parser.parse_args(argv)
    config = load_config(args.config)
    root = Path(config['root'])
    for path in (root,Path(config['archives']),Path(config['lock_path'])):
        require_local_path(path)
    root.mkdir(parents=True,exist_ok=True)
    if args.operation=='report':
        current = identity(config)
        reports = [json.loads(p.read_text()) for p in (root/'runs').glob('*/report.json')]
        valid_finals = []
        for path in (root/'runs').glob('*/report.json'):
            report = json.loads(path.read_text())
            if complete_final(report, current.get('applicability')) and report.get('identity_sha256')==current['sha256']:
                check_frozen(path.parent,report['spec'],current)
                valid_finals.append(report)
        output = {'schema':1,'reports':reports,'optimisation_rounds':read_jsonl(root/'rounds.jsonl'),
                  'resource_totals':resource_ledger(list((root/'runs').glob('*/commands.jsonl'))),
                  'final_success':bool(valid_finals)}
        print(json.dumps(output,indent=2))
        return 0
    ident = identity(config)
    if args.operation=='preflight':
        result = {'identity':ident,'hardware':preflight(root),
                  'adapters':{p:Adapter(p,config,root/'preflight'/p,None).capabilities() for p in PROJECTS},
                  'qualified':False}
        atomic_json(root/'preflight.json',result)
        print(json.dumps(result,indent=2))
        return 0
    if not args.run_id or Path(args.run_id).name!=args.run_id or args.run_id in ('.','..'):
        parser.error('a single-component --run-id is required')
    run = root/'runs'/args.run_id
    if args.operation=='resume':
        if json.loads((run/'identity.json').read_text()) != ident:
            raise ValueError('resume identity mismatch')
        spec = json.loads((run/'spec.json').read_text())
        check_frozen(run,spec,ident)
        if spec['tier']=='qualify':
            check_receipts(config,ident)
        audit = audit_command_journal(run/'commands.jsonl')
        if not audit['valid']:
            raise ValueError('incomplete/failed command journal prevents resume: '+str(audit['errors']))
    else:
        projects = args.project or (list(PROJECTS) if args.final else
            ['synthetic'] if args.operation=='screen' else list(PHASES[0]))
        if args.operation=='qualify' and 'synthetic' in projects:
            raise ValueError('synthetic screening cannot qualify an external project')
        if args.final and (projects!=list(PROJECTS) or args.jobs or args.scenario):
            raise ValueError('final qualification requires the complete fixed matrix')
        if args.final and args.operation!='qualify':
            raise ValueError('--final requires qualify')
        selected_jobs = args.jobs
        if selected_jobs is None and args.operation!='qualify':
            selected_jobs = [config.get('development_jobs',len(os.sched_getaffinity(0)))]
        for p in projects:
            if selected_jobs and any(not isinstance(j,int) or isinstance(j,bool) or j<1 for j in selected_jobs):
                raise ValueError('job counts must be positive')
            if args.operation=='qualify' and args.jobs and any(j not in JOBS[p] for j in args.jobs):
                raise ValueError('job count outside official project matrix')
        samples = args.samples if args.samples is not None else {'screen':1,'verify':2,'qualify':7}[args.operation]
        if samples<1 or (args.operation=='qualify' and samples<7):
            raise ValueError('positive samples; qualification requires at least seven pairs')
        cells = expected_cells(projects,selected_jobs,args.scenario or (
            ['warm-noop','source','missing','graph'] if args.operation!='qualify' else None),
            applicability=ident['applicability'])
        if not cells:
            raise ValueError('selected scenarios are inapplicable; no campaign cells to execute')
        spec = {'tier':args.operation,'samples':samples,'warmups':2 if args.operation=='qualify' else 0,
                'cells':cells,'final':args.final,'applicability':ident['applicability']}
        phase_gate(root,projects,ident)
        if args.operation=='qualify':
            check_receipts(config,ident)
        run.mkdir(parents=True,exist_ok=False)
        atomic_json(run/'identity.json',ident)
        atomic_json(run/'spec.json',spec)
        atomic_json(run/'cohort-start.json',{'identity_sha256':ident['sha256'],'spec_sha256':spec_digest(spec)})
    # Every worker must mount lock_path from the same physical local storage.
    exclusive = (config.get('controlled_diagnostics') is True or spec['tier']=='qualify' or
                 any(cell[2]=='cold-noop' for cell in spec['cells']))
    with MeasurementLock(path=config['lock_path'],exclusive=exclusive):
        with MeasurementLock(path=run/'cohort.lock',exclusive=True,blocking=False):
            report = execute(config,run,spec,ident,resume=args.operation=='resume')
    print(json.dumps(report,indent=2))
    return 0 if spec['tier']!='qualify' or report['qualification_passed'] else 3


if __name__=='__main__':
    try:
        raise SystemExit(main())
    except (ValueError,RuntimeError,OSError) as error:
        print(str(error),file=sys.stderr)
        raise SystemExit(2)

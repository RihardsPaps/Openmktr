#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Manage optional Openmktr Portage configuration. Installation activates nothing."""
import argparse
import difflib
from functools import cache
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import textwrap

BEGIN = '# BEGIN openmktr-manager\n'
END = '# END openmktr-manager\n'
PREFIX = 'openmktr-manager-'
OPT_INS = {'recursive', 'monitor', 'depfiles', 'statement_replay', 'pinned_recipes'}
FEATURE_LISTS = {
    'disabled_graph_optimizations': OPT_INS | {'evaluation', 'includes', 'compact', 'pattern_index', 'resolution'},
    'enabled_graph_optimizations': OPT_INS,
}
OPTIONS = {
    'disabled_graph_optimizations': ('', 'comma-separated features', 'Use none in the TUI to clear. Disable evaluation, includes, compact, pattern_index, resolution or any optional feature. Exclusions take priority.'),
    'enabled_graph_optimizations': ('', 'comma-separated features', 'Use none in the TUI to clear. Enable recursive, monitor, depfiles, statement_replay or pinned_recipes. Leave recursive unset for automatic selection.'),
    'build_stats': (False, 'boolean', 'Print build timing and optimization statistics; may increase log output.'),
    'regen_debug': (False, 'boolean', 'Explain Ninja regeneration decisions; useful for diagnosing repeated builds.'),
    'mode': ('direct', 'direct|ninja', 'Build mode; Ninja applies to compilation only.'),
    'jobs': ('', 'positive integer', 'Inherit Portage MAKEOPTS or set a fixed job count. The CPU shortcut overrides inheritance using the current CPU limit.'),
    'load': ('', 'nonnegative number', 'Empty inherits the load limit; zero serializes.'),
    'graph': ('default', 'default|off', 'Default selects graph optimizations automatically. Off disables all graph optimizations, including opt-ins.'),
    'recursive_cache': (False, 'boolean', 'Conservative recursive no-op certificates.'),
    'strict': (False, 'boolean', 'Reject known incompatible Make constructs.'),
    'workspace': (False, 'boolean', 'Retain prepared sources and outputs; requires Ninja and hooks.'),
    'root': ('/var/cache/openmktr/workspaces', 'absolute path', 'Cache owned by the Portage build user.'),
}


def settings(values):
    if set(values) - set(OPTIONS):
        raise ValueError('unknown setting')
    result = {k: v[0] for k, v in OPTIONS.items()}
    result.update(values)
    for key, allowed in FEATURE_LISTS.items():
        value = result[key]
        if not isinstance(value, str):
            raise ValueError('invalid ' + key)
        features = set(value.split(',')) if value else set()
        if features - allowed:
            raise ValueError('invalid ' + key)
        result[key] = ','.join(sorted(features))
    if result['mode'] not in ('direct', 'ninja') or result['graph'] not in ('off', 'default'):
        raise ValueError('invalid build mode or graph setting')
    for key, (default, kind, _) in OPTIONS.items():
        if not isinstance(result[key], type(default)):
            raise ValueError(key + ' must be ' + ('boolean' if kind == 'boolean' else 'text'))
    if result['jobs'] and not re.fullmatch(r'[1-9][0-9]*', result['jobs']):
        raise ValueError('jobs must be a positive integer')
    if result['load'] and (not re.fullmatch(r'[0-9]+(?:\.[0-9]+)?', result['load']) or not math.isfinite(float(result['load']))):
        raise ValueError('load must be finite and nonnegative')
    root = result['root']
    if not root.startswith('/var/cache/openmktr/') or '..' in Path(root).parts or any(c in root for c in '\n\r\x00'):
        raise ValueError('workspace root must be below /var/cache/openmktr')
    if result['workspace'] and result['mode'] != 'ninja':
        raise ValueError('persistent workspaces require Ninja mode')
    return result


def option_value(name, value):
    if type(OPTIONS[name][0]) is bool:
        if value.lower() not in ('true', 'false'):
            raise ValueError(name + ' must be true or false')
        return value.lower() == 'true'
    return '' if (name in ('jobs', 'load') and value == 'inherit') or (name in FEATURE_LISTS and value == 'none') else value


def environment(values, legacy=False):
    v = settings(values)
    if legacy:
        for key in (*FEATURE_LISTS, 'build_stats', 'regen_debug'): v.pop(key)
    return _render_environment(v)


def _render_environment(v):
    lines = [f'export MAKE="/usr/bin/omktr-portage"', f'export OMKTR_PORTAGE_MODE="{v["mode"]}"',
             f'export OMKTR_PORTAGE_GRAPH_OPTIMIZATIONS="{v["graph"]}"',
             f'export OMKTR_PORTAGE_RECURSIVE_CACHE="{int(v["recursive_cache"])}"',
             f'export OMKTR_PORTAGE_STRICT_COMPAT="{int(v["strict"])}"']
    flags = (' -j' + str(v['jobs']) if v['jobs'] else '') + (' -l' + str(v['load']) if v['load'] else '')
    if flags:
        lines.append('MAKEOPTS="${MAKEOPTS}' + flags + '"')
    if v['workspace']:
        lines += ['export OMKTR_WORKSPACE_ROOT=' + shlex.quote(v['root']),
                  'export EXTRA_ECONF="${EXTRA_ECONF} --enable-dependency-tracking"']
    if 'enabled_graph_optimizations' in v:
        lines.append(f'export OMKTR_PORTAGE_ENABLED_GRAPH_OPTIMIZATIONS="{v["enabled_graph_optimizations"]}"')
    if 'disabled_graph_optimizations' in v:
        lines += [f'export OMKTR_PORTAGE_DISABLED_GRAPH_OPTIMIZATIONS="{v["disabled_graph_optimizations"]}"', f'export OMKTR_PORTAGE_BUILD_STATS="{int(v["build_stats"])}"', f'export OMKTR_PORTAGE_REGEN_DEBUG="{int(v["regen_debug"])}"']
    return '# SPDX-License-Identifier: MPL-2.0\n# settings: ' + json.dumps(v, sort_keys=True) + '\n' + '\n'.join(lines) + '\n'


def managed_settings(text):
    stored = json.loads(text.split('# settings: ', 1)[1].splitlines()[0])
    if not isinstance(stored, dict):
        raise ValueError('invalid settings')
    # Verify the exact previous file format before upgrading on a reviewed save.
    graph = stored.get('graph')
    if 'enabled_graph_optimizations' not in stored and graph in ('safe', 'aggressive', 'off'):
        values = settings(dict(stored, graph='off' if graph == 'off' else 'default'))
        previous = dict(values, graph=graph)
        del previous['enabled_graph_optimizations']
        if 'disabled_graph_optimizations' not in stored:
            for key in ('disabled_graph_optimizations', 'build_stats', 'regen_debug'): del previous[key]
        return values, text == _render_environment(previous)
    values = settings(stored)
    return values, text == environment(values) or text == environment(values, legacy=True)


class Portage:
    def __init__(self):
        try:
            import portage
        except ImportError as error:
            raise RuntimeError('Portage Python module is required; run with the Gentoo system Python') from error
        self.module = portage
        self.db = portage.db[portage.root]

    def atom(self, value):
        atom = self.module.dep.Atom(value, allow_repo=True)
        if atom.blocker or atom.use:
            raise ValueError('blockers and USE dependencies are not package selections')
        return atom

    def matcher(self, package):
        candidates = self.db['vartree'].dbapi.match(package) + self.db['porttree'].dbapi.match(package)
        return lambda atom: self.module.match_from_list(atom, candidates)

    def packages(self):
        installed = set(self.db['vartree'].dbapi.cp_all())
        available = set(self.db['porttree'].dbapi.cp_all())
        return [dict(package=p, installed=p in installed, available=p in available) for p in sorted(installed | available)]


class Backend:
    def __init__(self, root=Path('/etc/portage'), portage=None):
        self.root = Path(root)
        self._portage = portage

    @property
    def portage(self):
        if self._portage is None: self._portage = Portage()
        return self._portage

    def snapshot(self):
        view = Backend(self.root, self.portage)
        files = {}
        def read(relative):
            key = str(relative)
            if key not in files:
                try: files[key] = self.read(relative)
                except (ValueError, RuntimeError, OSError) as exc: files[key] = exc
            if isinstance(files[key], Exception): raise files[key].with_traceback(None)
            return files[key]
        view.read = read
        view.classify = cache(view.classify)
        entries = view.entries()
        for name in {name for entry in entries for name in entry[3]}:
            try: read(Path('env') / name)
            except (ValueError, RuntimeError, OSError): pass
        indexed, broad = {}, []
        for entry in entries:
            atom = self.portage.atom(entry[2])
            key = getattr(atom, 'cp', None)
            if key is None and re.fullmatch(r'[A-Za-z0-9_+.-]+/[A-Za-z0-9_+.-]+', entry[2]): key = entry[2]
            if key and '*' not in key: indexed.setdefault(key, []).append(entry)
            else: broad.append(entry)
        def candidates(package):
            # Versioned selections need the full match, and broad entries keep file order.
            if not re.fullmatch(r'[A-Za-z0-9_+.-]+/[A-Za-z0-9_+.-]+', package):
                return entries
            exact = indexed.get(package, [])
            return sorted(exact + broad) if broad and exact else exact or broad
        view.candidates = candidates
        return view

    def read(self, relative):
        relative = Path(relative)
        if relative.is_absolute() or '..' in relative.parts:
            raise RuntimeError('unsafe configuration path')
        path = self.root / relative
        for item in (path, *path.parents):
            if item.is_symlink():
                raise RuntimeError('symlink configuration requires manual management: ' + str(item))
        return path.read_text() if path.exists() else ''

    def files(self):
        path = self.root / 'package.env'
        return sorted(p.relative_to(self.root) for p in path.rglob('*') if p.is_file()) if path.is_dir() else [Path('package.env')]

    def entries(self):
        result = []
        for path in self.files():
            for number, line in enumerate(self.read(path).splitlines()):
                words = line.split()
                if words and not words[0].startswith('#'):
                    result.append((path, number, words[0], words[1:]))
        return result

    def discover(self):
        snapshot = self.snapshot()
        return {row['package']: {**row, **snapshot.catalog_info(row['package'])}
                for row in self.portage.packages()}

    def catalog_info(self, package):
        try:
            info = self.show(package)
            if info['state'] == 'manual':
                try: info['settings'] = settings(self.adoption_settings(package, info['entries']))
                except (ValueError, RuntimeError, OSError) as exc:
                    info['effective_error'] = str(exc).strip() or type(exc).__name__ + ': settings unavailable'
            return info
        except (ValueError, RuntimeError, OSError) as exc:
            return dict(package=package, state='indeterminate', settings=None, entries=[],
                        effective_error=str(exc).strip() or type(exc).__name__ + ': settings unavailable')

    def candidates(self, package):
        return self.entries()

    def classify(self, name):
        """Return activation and uncertainty once per environment in a snapshot."""
        if name.startswith(PREFIX) or name in ('openmktr-direct', 'openmktr-ninja'):
            return True, False
        text = self.read(Path('env') / name)
        active = name.startswith('openmktr-') or '/omktr-portage' in text
        uncertain = (not text or re.search(r'\b(?:MAKE|MAKEOPTS|OMKTR_[A-Z_]+|EXTRA_ECONF)\s*=', text)
                     or any(x in text for x in ('$(', '`', 'source ', '. ', 'eval '))
                     or any(not re.match(r'\s*(?:#|$|(?:export\s+)?[A-Za-z_][A-Za-z_0-9]*=)', line)
                            for line in text.splitlines()))
        return active, bool(uncertain)

    def show(self, package):
        self.portage.atom(package)
        entries, activations = [], []
        match = managed = values = None
        uncertain = False
        for path, number, atom, names in self.candidates(package):
            if atom != package:
                if match is None:
                    match = self.portage.matcher(package)
                if not match(atom):
                    continue
            entries.append(dict(file=str(path), line=number+1, atom=atom, environments=names))
            for name in names:
                active, unknown = self.classify(name)
                uncertain |= unknown
                if active:
                    activations.append(atom)
                if managed is None and name.startswith(PREFIX):
                    managed = [x for x in names if x.startswith(PREFIX)]
        state = 'manual' if activations else 'disabled'
        if managed:
            state = 'managed' if activations == [package] else 'conflicting'
            if len(managed) == 1:
                text = self.read(Path('env') / managed[0])
                try:
                    values, valid = managed_settings(text)
                    uncertain |= not valid
                except (ValueError, IndexError):
                    uncertain = True
        return dict(package=package, state='indeterminate' if uncertain else state,
                    settings=values, entries=entries)

    def adoption_settings(self, package, entries):
        modes = set()
        for entry in entries:
            for name in entry['environments']:
                if not self.classify(name)[0]:
                    continue
                if entry['atom'] != package:
                    raise RuntimeError('overlapping activation atoms require manual resolution')
                if name not in ('openmktr-direct', 'openmktr-ninja'):
                    raise RuntimeError('custom environment cannot be adopted: ' + name)
                mode = name.split('-')[-1]
                expected = f'export MAKE="/usr/bin/omktr-portage"\nexport OMKTR_PORTAGE_MODE="{mode}"\n'
                text = self.read(Path('env') / name)
                clean = '\n'.join(x for x in text.splitlines() if x.strip() and not x.lstrip().startswith('#')) + '\n'
                if clean != expected:
                    raise RuntimeError('custom environment cannot be adopted: ' + name)
                modes.add(mode)
        if len(modes) > 1:
            raise RuntimeError('conflicting activation modes require manual resolution')
        return {'mode': modes.pop()} if modes else {}

    def plan(self, action, packages, values):
        view = self.snapshot()
        edits, environments, additions = {}, {}, []
        for package in sorted(set(packages)):
            info = view.show(package)
            if info['state'] in ('conflicting', 'indeterminate'):
                raise RuntimeError(package + ': resolve conflicting/custom entries manually')
            if info['state'] == 'manual' and action != 'adopt':
                raise RuntimeError(package + ': explicit adopt is required')
            adopted = view.adoption_settings(package, info['entries']) if action == 'adopt' else {}
            for entry in info['entries']:
                if entry['atom'] != package:
                    continue
                path = entry['file']
                if path not in edits:
                    edits[path] = view.read(path).splitlines(keepends=True)
                keep = [x for x in entry['environments'] if not x.startswith(PREFIX)
                        and not (action == 'adopt' and x in ('openmktr-direct', 'openmktr-ninja'))]
                edits[path][entry['line'] - 1] = package + ' ' + ' '.join(keep) + '\n' if keep else ''
            if action == 'disable':
                continue
            v = settings({**adopted, **(info['settings'] or {}), **values})
            if v['workspace'] and BEGIN not in view.read('bashrc'):
                raise RuntimeError('run setup-workspaces before enabling persistent workspaces')
            name = PREFIX + hashlib.sha256(package.encode()).hexdigest()[:24]
            path = Path('env') / name
            previous = view.read(path)
            if previous:
                try:
                    _, valid = managed_settings(previous)
                    if not valid:
                        raise ValueError('custom environment')
                except (ValueError, IndexError) as error:
                    raise RuntimeError('reserved environment file contains custom settings') from error
            environments[str(path)] = environment(v)
            additions.append(package + ' ' + name + '\n')
        updates = {path: ''.join(lines) for path, lines in edits.items()}
        if additions:
            path = 'package.env/openmktr-manager' if (self.root / 'package.env').is_dir() else 'package.env'
            text = updates[path] if path in updates else view.read(path)
            if BEGIN not in text:
                text += ('\n' if text and not text.endswith('\n') else '') + BEGIN + END
            if text.count(BEGIN) != 1 or text.count(END) != 1:
                raise RuntimeError('invalid manager block')
            head, block = text.split(BEGIN)
            body, tail = block.split(END)
            updates[path] = head + BEGIN + ''.join(sorted(body.splitlines(True) + additions)) + END + tail
        updates.update(environments)
        changes = {p: dict(before=before, after=v) for p, v in updates.items() if (before := view.read(p)) != v}
        return dict(action=action, packages=packages, values=values, changes=changes)

    def setup(self, values=None):
        values = {'root': settings(values or {})['root']}
        text = self.read('bashrc')
        block = BEGIN + 'if [[ -n ${OMKTR_WORKSPACE_ROOT} ]]; then\n source /usr/share/openmktr/workspace-hooks.sh\nfi\n' + END
        if BEGIN in text:
            if block not in text:
                raise RuntimeError('custom workspace hooks require manual resolution')
            after = text
        elif text.strip():
            raise RuntimeError('existing bashrc requires manual hook composition')
        else:
            after = text + block
        return dict(action='setup-workspaces', packages=[], values=values, changes={'bashrc': dict(before=text, after=after)} if text != after else {})

    def recover(self):
        import fcntl
        with (self.root / '.openmktr-manager.lock').open('a') as handle:
            fcntl.flock(handle, fcntl.LOCK_EX)
            journal = self.root / '.openmktr-manager-transaction'
            plan = json.loads(self.read(journal.name))
            for relative, change in plan['changes'].items():
                if self.read(relative) not in (change['before'], change['after']):
                    raise RuntimeError('manual edits prevent recovery: ' + relative)
            for relative, change in reversed(list(plan['changes'].items())):
                atomic(self.root / relative, change['before'])
            journal.unlink()

    def apply(self, plan):
        import fcntl
        self.root.mkdir(parents=True, exist_ok=True)
        lock = self.root / '.openmktr-manager.lock'
        self.read(lock.name)
        with lock.open('a') as handle:
            fcntl.flock(handle, fcntl.LOCK_EX)
            expected = self.setup(plan['values']) if plan['action'] == 'setup-workspaces' else self.plan(plan['action'], plan['packages'], plan['values'])
            if expected != plan:
                raise RuntimeError('configuration changed since review; refresh the preview')
            journal = self.root / '.openmktr-manager-transaction'
            if journal.exists():
                raise RuntimeError('interrupted transaction: inspect .openmktr-manager-transaction before retrying')
            if plan['action'] == 'setup-workspaces':
                import pwd
                owner = pwd.getpwnam('portage')
                cache = Path(plan['values']['root'])
                if any(x.is_symlink() for x in (cache, *cache.parents)):
                    raise RuntimeError('cache must not be a symlink')
                if cache.exists() and cache.stat().st_uid != owner.pw_uid:
                    raise RuntimeError('existing cache must belong to the Portage build user')
                cache.mkdir(parents=True, exist_ok=True)
                os.chown(cache, owner.pw_uid, owner.pw_gid)
                cache.chmod(0o700)
            atomic(journal, json.dumps(plan))
            # Keep the journal for explicit recovery if publication fails.
            for relative, change in sorted(plan['changes'].items(), key=lambda x: not x[0].startswith('env/')):
                path = self.root / relative
                self.read(relative)
                path.parent.mkdir(parents=True, exist_ok=True)
                atomic(path, change['after'])
            journal.unlink()


def atomic(path, text):
    fd, name = tempfile.mkstemp(dir=path.parent, prefix='.openmktr-')
    try:
        mode = path.stat().st_mode & 0o777 if path.exists() else 0o644
        with os.fdopen(fd, 'w') as stream:
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(name, mode)
        os.replace(name, path)
    finally:
        if os.path.exists(name):
            os.unlink(name)


def diff(plan):
    return ''.join(''.join(difflib.unified_diff(c['before'].splitlines(True), c['after'].splitlines(True), fromfile=p, tofile=p)) for p, c in plan['changes'].items()) or 'No changes.\n'


def save(backend, plan):
    if os.geteuid() == 0:
        backend.apply(plan)
        return
    helper = Path('/usr/bin/omktr-manager')
    if not helper.exists():
        raise RuntimeError('install the manager before elevation, or run the CLI with administrative privileges')
    result = subprocess.run(['pkexec', str(helper), '_apply'], input=json.dumps(plan), text=True, capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr or 'Authentication cancelled or unavailable; pending edits retained. Use the privileged CLI to apply.')


def trial_files(tree):
    """Only regular files in the disposable build directory are measured."""
    records = {}
    for folder, dirs, names in os.walk(tree):
        dirs[:] = [item for item in dirs if item != '.openmktr']
        for name in names:
            path = Path(folder) / name
            if not path.is_symlink() and path.is_file() and name != '.openmktr.lock':
                info = path.stat()
                records[str(path.relative_to(tree))] = [info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns]
    return records


def trial(backend, package, values, source, phases, adapter=None):
    """Run the installed phase adapter in a private tree, never an ebuild or a merge."""
    import shutil
    import time
    phases = phases or ['compile=all', 'compile=all']
    steps = []
    for item in phases:
        phase, _, target = item.partition('=')
        if phase not in ('configure', 'compile', 'test', 'install', 'remove') or not re.fullmatch(r'[A-Za-z0-9_./+][A-Za-z0-9_./+-]*', target):
            raise ValueError('use configure, compile, test, install or remove followed by =TARGET')
        steps.append((phase, target))
    if not source.is_dir() or not (source / 'Makefile').is_file():
        raise ValueError('provide a trusted prepared Makefile directory')
    if (source / '.openmktr').exists() or any(path.is_symlink() for path in source.rglob('*')):
        raise ValueError('trial requires a source tree without symlinks or previous managed graphs')
    plan = backend.plan('configure', [package], values)
    actual = settings({**(backend.show(package)['settings'] or {}), **values})
    reverse = {'changes': {path: dict(before=change['after'], after=change['before'])
                           for path, change in plan['changes'].items()}}
    adapter = Path(adapter) if adapter else Path(__file__).resolve().with_name('omktr-portage')
    binary = adapter.with_name('omktr')
    if not adapter.is_file() or not binary.is_file():
        raise RuntimeError('install the adapter and omktr in the same directory')
    record = dict(schema=1, package=package, adapter=str(adapter), activation=diff(plan),
                  rollback=diff(reverse), persistent_workspace=actual['workspace'],
                  ccache_in_path=bool(shutil.which('ccache')), phases=[], applied=False)
    with tempfile.TemporaryDirectory(prefix='omktr-trial-') as directory:
        temporary = Path(directory)
        if temporary.is_relative_to(source.resolve()):
            raise RuntimeError('trial source and temporary directory must not overlap')
        tree, stage = temporary / 'source', temporary / 'stage'
        stage.mkdir()
        shutil.copytree(source, tree)
        fingerprint = hashlib.sha256()
        for name in sorted(trial_files(tree)):
            with (tree / name).open('rb') as stream:
                fingerprint.update(os.fsencode(name) + b'\0' + hashlib.file_digest(stream, 'sha256').digest())
        record['source_sha256'] = fingerprint.hexdigest()
        env = {k: v for k, v in os.environ.items() if not k.startswith(('OMKTR_PORTAGE_', 'OMKTR_WORKSPACE_'))}
        for line in environment(actual).splitlines():
            if line.startswith('export OMKTR_PORTAGE_'):
                key, value = shlex.split(line)[1].split('=', 1)
                env[key] = value
        env.update(DESTDIR=str(stage), D=str(stage), MAKE=str(adapter))
        if actual['workspace']:
            prefix = [binary, 'workspace', 'run', '--name', package, '--root', temporary / 'cache']
            subprocess.run([*prefix, '--source', tree, '--', '/bin/true'], env=env,
                           cwd=temporary, check=True, stdout=sys.stderr)
            tree = Path(subprocess.check_output([binary, 'workspace', 'path', '--name', package,
                                                '--root', temporary / 'cache'], env=env, text=True).strip())
            record['profile'] = tree.parent.parent.name
        else:
            record['profile'] = None
        options = [flag + actual[key] for key, flag in [('jobs', '-j'), ('load', '-l')] if actual[key]]
        for phase, target in steps:
            before = trial_files(tree)
            args = [adapter, *options, target, 'DESTDIR=' + str(stage)]
            if actual['workspace']:
                args = [*prefix, '--', *args]
            start = time.monotonic_ns()
            outcome = subprocess.run(args, cwd=tree, env=env | {'EBUILD_PHASE': phase}, stdout=sys.stderr)
            elapsed = time.monotonic_ns() - start
            after = trial_files(tree)
            record['phases'].append(dict(phase=phase, target=target, exit=outcome.returncode,
                                         mode=actual['mode'] if phase == 'compile' else 'direct',
                                         elapsed_ns=elapsed, staged_files=len(trial_files(stage)),
                                         changed_files=sum(before.get(k) != after.get(k) for k in before.keys() | after.keys())))
            if outcome.returncode:
                break
    return record



def visible_packages(information, query, scope):
    query = query.lower()
    return [p for p, row in information.items() if query in p.lower() and
            (scope == 'all' or (scope == 'configured' and row['state'] != 'disabled') or row.get(scope, False))]


class Controller:
    def __init__(self, backend):
        self.backend = backend
        self.pending = None
        self.reviewed = False

    @staticmethod
    def initial_settings(packages, information):
        if not packages:
            raise RuntimeError('select at least one package')
        values = []
        defaults = settings({})
        for package in packages:
            info = information[package]
            if info.get('effective_error'):
                raise RuntimeError(package + ': ' + info['effective_error'])
            if info['state'] in ('conflicting', 'indeterminate'):
                raise RuntimeError('Resolve conflicting or custom package environments manually before editing.')
            values.append(info['settings'] or defaults)
        return {key: values[0][key] if all(v[key] == values[0][key] for v in values) else None
                for key in OPTIONS}

    def stage(self, action, packages, values):
        if self.pending:
            raise RuntimeError('Save or discard the pending batch before staging another batch')
        self.reviewed = False
        self.pending = self.backend.setup(values) if action == 'setup-workspaces' else self.backend.plan(action, packages, values)
        return diff(self.pending)

    def save(self):
        if self.pending:
            save(self.backend, self.pending)
            self.pending = None


def workspace(request, elevate=True):
    allowed = {'action', 'root', 'name', 'profile', 'compression', 'idle_seconds',
               'max_bytes', 'apply_review'}
    if set(request) - allowed:
        raise ValueError('unknown workspace request field')
    action = request.get('action', 'list')
    if action not in ('list', 'status', 'pack', 'unpack', 'gc', 'storage', 'prune'):
        raise ValueError('invalid workspace action')
    review = request.get('apply_review')
    if action == 'prune':
        if not re.fullmatch(r'[0-9]+', str(request.get('max_bytes'))):
            raise ValueError('enter a nonnegative budget in bytes')
        if review is not None and not re.fullmatch(r'[a-f0-9]{64}', str(review)):
            raise ValueError('review the cleanup plan before applying')
    elif review is not None or request.get('max_bytes') is not None:
        raise ValueError('budget and review require the prune action')
    root = settings({'root': request.get('root', OPTIONS['root'][0])})['root']
    for parent in (Path(root), *Path(root).parents):
        if parent.is_symlink():
            raise ValueError('workspace root must not traverse symlinks')
    try:
        owned = Path(root).stat().st_uid == os.geteuid()
    except (FileNotFoundError, PermissionError):
        owned = False
    if elevate and not owned and os.geteuid() != 0:
        result = subprocess.run(['pkexec', '/usr/bin/omktr-manager', '_workspace'],
                                input=json.dumps(request), text=True, capture_output=True)
    else:
        command = ['/usr/bin/omktr', 'workspace', action, '--root', root]
        for key in ('name', 'profile'):
            value = request.get(key)
            if value:
                if not isinstance(value, str) or '\n' in value or '\x00' in value:
                    raise ValueError('invalid workspace selector')
                command += ['--' + key, value]
        if action in ('pack', 'gc'):
            compression = request.get('compression', 'xz')
            if compression not in ('xz', 'zstd'): raise ValueError('invalid compression')
            command += ['--compression', compression]
        if action in ('gc', 'prune', 'storage'):
            idle = float(request.get('idle_seconds', 3600))
            if not math.isfinite(idle) or idle < 0: raise ValueError('invalid idle age')
            command += ['--idle-seconds', str(idle)]
        if action == 'prune':
            command += ['--max-bytes', str(request['max_bytes'])]
            if review is not None:
                command += ['--apply', '--review-id', str(review)]
        result = subprocess.run(command, text=True, capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr or 'Workspace operation cancelled or failed')
    return result.stdout


def cleanup_preview(plan):
    """Render the helper's exact selection. Never make a second local choice."""
    lines = [f"Budget {plan['limit_bytes']:,} bytes",
             f"Logical bytes {plan['bytes_before']:,} → {plan['bytes_after']:,}",
             f"Selected allocation {plan['selected_allocated_bytes']:,} bytes",
             f"Minimum after pruning {plan['minimum_bytes'] if plan['minimum_bytes'] is not None else 'unknown'}"]
    if not plan['within_limit']:
        lines.append("Protected or busy profiles prevent meeting this budget.")
    deleting = {(row['name'], row['profile']) for row in plan['selected']}
    for item in plan['profiles']:
        if (item['name'], item['profile']) in deleting:
            label = 'DELETE'
        elif item['packable']:
            label = 'Can pack first'
        else:
            label = 'Keep'
        explanation = ', '.join(item['protected']) or 'idle archive'
        name = json.dumps(item['name'], ensure_ascii=True)[1:-1]
        lines.append(f"{label}   {name}   {item['profile']}   {item['bytes']:,} bytes   {explanation}")
    for name in plan['busy_packages']:
        lines.append(f"Locked package {name}, size unknown")
    return '\n'.join(lines)


class SettingsDraft:
    """Keep untouched values independent for every package in a batch."""
    def __init__(self, initial):
        self.initial = initial
        self.edits = {}

    def set(self, key, value):
        if value == self.initial[key]:
            self.edits.pop(key, None)
        else:
            self.edits[key] = value


def gui(backend):
    try:
        import tkinter as tk
        from tkinter import ttk, messagebox
    except ImportError as error:
        raise RuntimeError('install Python Tkinter / enable the gui USE flag') from error
    import threading
    app = tk.Tk()
    app.title('Openmktr Portage Manager')
    app.geometry(f'{min(1280, app.winfo_screenwidth()-60)}x{min(850, app.winfo_screenheight()-80)}')
    app.minsize(640, 480)
    normal_geometry = []
    def fullscreen(event=None):
        enabled = bool(app.attributes('-fullscreen'))
        if not enabled: normal_geometry[:] = [app.geometry()]
        app.attributes('-fullscreen', not enabled)
        if enabled and normal_geometry: app.geometry(normal_geometry[0])
    app.bind('<F11>', fullscreen)
    app.bind('<Escape>', lambda event: fullscreen() if app.attributes('-fullscreen') else None)
    from tkinter import font as tkfont
    if 'Liberation Sans' in tkfont.families(app):
        for name in ('TkDefaultFont', 'TkTextFont', 'TkMenuFont', 'TkHeadingFont'):
            tkfont.nametofont(name).configure(family='Liberation Sans', size=10)
        tkfont.nametofont('TkFixedFont').configure(family='Liberation Mono', size=9)
    family = tkfont.nametofont('TkDefaultFont').actual('family')
    style = ttk.Style(app)
    if 'clam' in style.theme_names(): style.theme_use('clam')
    style.configure('.', background='#f3f5f7', foreground='#243447')
    style.configure('TNotebook', background='#f3f5f7', borderwidth=0)
    style.configure('Treeview', background='white', fieldbackground='white', rowheight=27)
    style.map('Treeview', background=[('selected', '#d9eafa')], foreground=[('selected', '#173b61')])
    style.map('TNotebook.Tab', background=[('selected', 'white')])
    style.configure('TButton', padding=(5, 4))
    style.configure('TNotebook.Tab', padding=(7, 5))
    style.configure('Heading.TLabel', font=(family, 17, 'bold'))
    style.configure('Title.TLabel', font=(family, 11, 'bold'))
    controller = Controller(backend)
    selected, information = [], {}
    draft = SettingsDraft(settings({}))
    loading = False
    rendering = False
    result_count = 0
    busy = False
    auxiliary_buttons = []
    cpu_button = None
    def auxiliary(parent, **options):
        button = ttk.Button(parent, **options)
        auxiliary_buttons.append(button)
        return button
    shell = ttk.Frame(app, padding=8)
    shell.pack(fill='both', expand=True)
    header = ttk.Frame(shell)
    header.pack(fill='x', pady=(0, 4))
    ttk.Label(header, text='Openmktr Portage Manager', style='Heading.TLabel').pack(side='left')
    ttk.Button(header, text='Fullscreen (F11)', command=fullscreen).pack(side='right')
    navigation = ttk.Notebook(shell)
    navigation.pack(fill='both', expand=True)
    package_page = ttk.Frame(navigation, padding=6)
    workspace_page = ttk.Frame(navigation, padding=6)
    navigation.add(package_page, text='Packages')
    navigation.add(workspace_page, text='Workspace manager')
    split = ttk.Panedwindow(package_page, orient='horizontal')
    split.pack(fill='both', expand=True)
    browser = ttk.Frame(split, padding=(0, 0, 6, 0))
    editor = ttk.Frame(split, padding=(6, 0, 0, 0))
    # Let the pane weights determine initial widths, independent of the
    # catalog column widths and the longest package in the selection.
    browser.pack_propagate(False)
    editor.pack_propagate(False)
    split.add(browser, weight=2)
    split.add(editor, weight=3)
    ttk.Label(browser, text='Package catalog', style='Title.TLabel').pack(anchor='w')
    query = tk.StringVar(app)
    scope = tk.StringVar(app, value='all')
    ttk.Label(browser, text='Search category or package').pack(anchor='w', pady=(4, 2))
    search = ttk.Entry(browser, textvariable=query)
    search.pack(fill='x')
    ttk.Combobox(browser, textvariable=scope, values=('all', 'installed', 'available', 'configured'), state='readonly').pack(fill='x', pady=8)
    holder = ttk.Frame(browser)
    table = ttk.Treeview(holder, columns=('installed', 'state'), selectmode='extended')
    for key, label, width in (('#0', 'Package', 205), ('installed', 'Installed', 65), ('state', 'Configuration', 100)):
        table.heading(key, text=label)
        table.column(key, width=width, minwidth=165 if key == '#0' else 40, stretch=key == '#0')
    scrollbar = ttk.Scrollbar(holder, command=table.yview)
    horizontal = ttk.Scrollbar(holder, orient='horizontal', command=table.xview)
    horizontal.pack(side='bottom', fill='x')
    table.configure(yscrollcommand=scrollbar.set, xscrollcommand=horizontal.set)
    scrollbar.pack(side='right', fill='y')
    table.pack(side='left', fill='both', expand=True)
    count = tk.StringVar(app, value='Loading catalog...')
    filters = ttk.Frame(browser)
    filters.pack(fill='x')
    filters.columnconfigure((0, 1), weight=1, uniform='filters')
    ttk.Label(browser, textvariable=count).pack(anchor='w', pady=3)
    title = tk.StringVar(app, value='Select a package')
    hint = tk.StringVar(app, value='Use Ctrl or Shift to select multiple packages.')
    ttk.Label(editor, textvariable=title, style='Title.TLabel').pack(anchor='w')
    hint_label = ttk.Label(editor, textvariable=hint, wraplength=510)
    hint_label.pack(anchor='w', pady=(2, 4))
    editor.bind('<Configure>', lambda e: hint_label.configure(wraplength=max(80, e.width-32)))
    tabs = ttk.Notebook(editor)
    variables, fields, inherits, pages = {}, {}, {}, {}
    inherit_fields = {}
    reset_buttons = []
    groups = [('Build', ('mode', 'strict')), ('Performance', ('jobs', 'load', 'graph', 'recursive_cache', 'enabled_graph_optimizations', 'disabled_graph_optimizations', 'build_stats', 'regen_debug')), ('Workspaces', ('workspace', 'root'))]
    labels = dict(enabled_graph_optimizations='Optional graph optimizations', disabled_graph_optimizations='Excluded graph optimizations', build_stats='Build statistics', regen_debug='Regeneration explanations', mode='Build mode', strict='Strict compatibility', jobs='Parallel jobs', load='Load limit', graph='Graph optimizations', recursive_cache='Recursive no-op cache', workspace='Persistent workspace', root='Workspace cache root')
    error = tk.StringVar(app)
    status = tk.StringVar(app, value='Loading package catalog...')

    def changed(key):
        if loading or busy: return
        value = variables[key].get()
        if type(OPTIONS[key][0]) is bool:
            value = None if value == -1 else bool(value)
            fields[key].configure(text='Mixed (unchanged)' if value is None else 'Enabled')
        if key in inherits and inherits[key].get(): value = ''
        if value is None or value == 'Mixed (unchanged)': draft.edits.pop(key, None)
        else: draft.set(key, value)
        if key in inherits:
            fields[key].configure(state='disabled' if inherits[key].get() else 'normal')
        error.set('')

    def reset(key):
        nonlocal loading
        if busy: return
        if not loading and controller.pending:
            controller.pending = None
            write_preview('')
        loading = True
        value = draft.initial[key]
        variables[key].set((-1 if type(OPTIONS[key][0]) is bool else 'Mixed (unchanged)') if value is None else value)
        if key in inherits: inherits[key].set(value == '')
        draft.edits.pop(key, None)
        if type(OPTIONS[key][0]) is bool:
            fields[key].state(['alternate'] if value is None else ['!alternate'])
            fields[key].configure(text='Mixed (unchanged)' if value is None else 'Enabled')
        loading = False
        controls()

    for name, keys in groups:
        container = ttk.Frame(tabs)
        canvas = tk.Canvas(container, width=1, highlightthickness=0)
        bar = ttk.Scrollbar(container, command=canvas.yview)
        canvas.configure(yscrollcommand=bar.set)
        bar.pack(side='right', fill='y'); canvas.pack(fill='both', expand=True)
        page = ttk.Frame(canvas, padding=16)
        window = canvas.create_window(0, 0, anchor='nw', window=page)
        page.bind('<Configure>', lambda e, c=canvas: c.configure(scrollregion=c.bbox('all')))
        def resize_settings(event, c=canvas, w=window, page=page):
            c.itemconfigure(w, width=event.width)
            for child in page.winfo_children():
                if isinstance(child, ttk.Label): child.configure(wraplength=max(80, event.width-40))
        canvas.bind('<Configure>', resize_settings)
        page.columnconfigure(0, weight=1)
        tabs.add(container, text=name)
        page.tab_container = container
        pages[name] = page
        for index, key in enumerate(keys):
            row = index * 4
            default, kind, help_text = OPTIONS[key]
            ttk.Label(page, text=labels[key], style='Title.TLabel').grid(row=row, column=0, sticky='w', pady=(8, 4))
            variable = tk.IntVar(app, value=-1) if type(default) is bool else tk.StringVar(app)
            variables[key] = variable
            if type(default) is bool:
                field = ttk.Checkbutton(page, text='Enabled', variable=variable, command=lambda k=key: changed(k))
            elif key in ('mode', 'graph'):
                field = ttk.Combobox(page, textvariable=variable, width=12, values=kind.split('|') + ['Mixed (unchanged)'], state='readonly')
                field.bind('<<ComboboxSelected>>', lambda e, k=key: changed(k))
            else:
                field = ttk.Entry(page, textvariable=variable, width=12)
                variable.trace_add('write', lambda *args, k=key: changed(k))
            fields[key] = field
            field.grid(row=row+1, column=0, sticky='ew')
            reset_button = ttk.Button(page, text='Keep existing', command=lambda k=key: reset(k))
            reset_button.grid(row=row+1, column=1, padx=(8, 0))
            reset_buttons.append(reset_button)
            ttk.Label(page, text=help_text + ' Default: ' + (str(default) if type(default) is bool else str(default or 'inherit / none')) + '.', wraplength=320).grid(row=row+2, column=0, columnspan=2, sticky='w', pady=(4, 6))
            if key in ('jobs', 'load'):
                inherits[key] = tk.BooleanVar(app)
                inherit_fields[key] = ttk.Checkbutton(page, text='Inherit from Portage', variable=inherits[key], command=lambda k=key: changed(k))
                inherit_fields[key].grid(row=row+3, column=0, sticky='w')
    review = ttk.Frame(tabs, padding=12)
    tabs.add(review, text='Review')
    summary = tk.StringVar(app, value='Review changes to see the affected packages and exact file diff.')
    ttk.Label(review, textvariable=summary, wraplength=510).pack(anchor='w', pady=(0, 8))
    diff_frame = ttk.Frame(review)
    review_buttons = ttk.Frame(review)
    review_buttons.pack(side='bottom', fill='x', pady=(4, 0))
    diff_frame.pack(fill='both', expand=True)
    preview = tk.Text(diff_frame, wrap='none', height=14, width=45, font='TkFixedFont', state='disabled')
    xbar = ttk.Scrollbar(diff_frame, orient='horizontal', command=preview.xview)
    ybar = ttk.Scrollbar(diff_frame, command=preview.yview)
    preview.configure(xscrollcommand=xbar.set, yscrollcommand=ybar.set)
    xbar.pack(side='bottom', fill='x'); ybar.pack(side='right', fill='y')
    preview.pack(fill='both', expand=True)
    # Pack the actions before the expanding notebook so they stay reachable.
    actions = ttk.Frame(editor)
    actions.pack(side='bottom', fill='x')
    ttk.Label(editor, textvariable=error, foreground='#a32b26', wraplength=300).pack(side='bottom', anchor='w')
    tabs.pack(fill='both', expand=True)
    ttk.Label(shell, textvariable=status).pack(before=navigation, side='bottom', anchor='w', pady=(4, 0))

    def write_preview(text):
        preview.configure(state='normal'); preview.delete('1.0', 'end'); preview.insert('1.0', text); preview.configure(state='disabled')

    def permit_discard():
        return not (draft.edits or controller.pending) or messagebox.askyesno('Discard changes?', 'Discard current unsaved changes?', parent=app)

    def controls():
        for button in auxiliary_buttons:
            button.configure(state='disabled' if busy else 'normal')
        states = [information[p]['state'] for p in selected]
        valid = bool(selected) and not any(s in ('conflicting', 'indeterminate') for s in states)
        if cpu_button is not None: cpu_button.configure(state='normal' if valid and not busy and not controller.pending else 'disabled')
        for widget, enabled in ((configure, valid and 'manual' not in states), (adopt, valid and 'manual' in states), (disable, valid and 'manual' not in states), (save_button, bool(controller.pending))):
            widget.configure(state='normal' if enabled and not busy and (widget == save_button or not controller.pending) else 'disabled')
        for widget in [*inherit_fields.values(), *reset_buttons]:
            widget.configure(state='normal' if valid and not busy and not controller.pending else 'disabled')
        for key, field in fields.items():
            inherited = key in inherits and inherits[key].get()
            field.configure(state='disabled' if not valid or busy or controller.pending or inherited else 'readonly' if isinstance(field, ttk.Combobox) else 'normal')

    def clear():
        if busy: return
        controller.pending = None
        for key in variables: reset(key)
        write_preview(''); error.set(''); controls()

    def counts(visible_selected):
        hidden = len(selected) - visible_selected
        suffix = f' ({hidden} hidden)' if hidden else ''
        noun = 'result' if result_count == 1 else 'results'
        count.set(f'{result_count} {noun} / {len(selected)} selected' + suffix)
        title.set('Select a package' if not selected else
                  selected[0] if len(selected) == 1 and not hidden else
                  f'{len(selected)} selected' + suffix)

    def selection(event=None, *, clear_all=False):
        nonlocal selected, draft
        if loading or rendering: return
        if busy:
            table.selection_set([p for p in selected if table.exists(p)])
            return
        visible = table.selection()
        upcoming = [] if clear_all else [p for p in selected if not table.exists(p)] + list(visible)
        if set(upcoming) == set(selected): return
        if not permit_discard():
            table.selection_set([p for p in selected if table.exists(p)]); return
        selected = upcoming
        if clear_all:
            table.selection_remove(*visible)
            tabs.select(pages['Build'].tab_container)
        controller.pending = None
        write_preview('')
        try:
            draft = SettingsDraft(controller.initial_settings(selected, information) if selected else settings({}))
            if not selected:
                hint.set('Use Ctrl or Shift to select multiple packages.')
            elif any(value is None for value in draft.initial.values()):
                hint.set('Mixed values stay unchanged until edited.')
            else:
                hint.set('Edit settings, then review changes before saving.')
        except (RuntimeError, ValueError, OSError) as exc:
            draft = SettingsDraft(settings({}))
            hint.set(str(exc))
        for key in variables: reset(key)
        counts(0 if clear_all else len(visible))
        error.set(''); controls()

    render_generation = [0]
    search_timer = []
    def refresh(*args):
        nonlocal rendering, result_count
        if busy: return
        render_generation[0] += 1
        generation = render_generation[0]
        rendering = True
        table.delete(*table.get_children())
        filtered = visible_packages(information, query.get(), scope.get())
        # Keep selection changes independent of the number of rows in Tk.
        result_count = len(filtered)
        def batch(offset=0):
            nonlocal rendering
            if generation != render_generation[0]: return
            for p in filtered[offset:offset+100]:
                row = information[p]
                table.insert('', 'end', iid=p, text=p, values=('Yes' if row['installed'] else 'No', row['state']))
            if offset+100 < len(filtered): app.after(1, lambda: batch(offset+100))
            else:
                visible = [p for p in selected if table.exists(p)]
                table.selection_set(visible)
                rendering = False
                counts(len(visible))
        batch()

    def search_changed(*args):
        if search_timer: app.after_cancel(search_timer.pop())
        search_timer[:] = [app.after(200, lambda: (search_timer.clear(), refresh()))]

    def stage(action):
        if busy: return
        try:
            values = draft.edits if action in ('configure', 'adopt') else {'root': variables['root'].get()} if action == 'setup-workspaces' else {}
            text = controller.stage(action, selected, values)
            scope_label = 'Portage hooks' if action == 'setup-workspaces' else f'{len(selected)} selected'
            summary.set(f'{action.title()} · {scope_label}')
            details = ', '.join(labels[k] + ' = ' + str(v) for k, v in values.items())
            if action != 'setup-workspaces':
                details += '\n' + '\n'.join(selected)
            write_preview(text + '\n\n' + details)
            tabs.select(review)
            controls()
        except (ValueError, RuntimeError, OSError) as exc:
            error.set(str(exc))
            key = next((k for k in fields if k in str(exc)), next(iter(draft.edits), 'mode'))
            tabs.select(pages[next(name for name, keys in groups if key in keys)].tab_container)
            fields[key].focus_set()

    def back():
        if busy: return
        controller.pending = None; write_preview(''); tabs.select(pages['Build'].tab_container); controls()

    def background(work, done, description='Working; controls are temporarily unavailable...'):
        nonlocal busy
        if busy: return
        busy = True; error.set(''); status.set(description); controls()
        def worker():
            nonlocal result, failure
            try:
                result = work()
            except Exception as exc:
                failure = str(exc).strip() or type(exc).__name__ + ': operation failed'
        def poll():
            nonlocal busy
            if thread.is_alive():
                app.after(60, poll)
                return
            busy = False
            status.set(failure or 'Ready')
            if failure: error.set(failure)
            else: done(result)
            controls()
        result = failure = None
        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        app.after(60, poll)

    def loaded(result):
        nonlocal information, selected
        information = result
        selected = [p for p in selected if p in information]
        refresh()
        if selected:
            try: draft.initial = controller.initial_settings(selected, information)
            except (ValueError, RuntimeError, OSError) as exc:
                draft.initial = settings({})
                hint.set(str(exc))
            for key in variables: reset(key)

    def commit():
        if not controller.pending: return
        def work():
            controller.save()
            return backend.discover()
        def done(result):
            draft.edits.clear(); loaded(result); status.set('Changes saved')
        background(work, done)

    configure = ttk.Button(actions, text='Review changes', command=lambda: stage('configure')); configure.pack(side='left')
    adopt = ttk.Button(actions, text='Adopt', command=lambda: stage('adopt')); adopt.pack(side='left', padx=8)
    disable = ttk.Button(actions, text='Disable', command=lambda: stage('disable')); disable.pack(side='left')
    auxiliary(review_buttons, text='Back', command=back).pack(side='left')
    save_button = ttk.Button(review_buttons, text='Save changes', command=commit); save_button.pack(side='left', padx=3)
    auxiliary(review_buttons, text='Discard', command=lambda: clear() if permit_discard() else None).pack(side='left')
    ttk.Label(pages['Workspaces'], text='Persistent workspaces require Ninja mode and installed Portage hooks.', wraplength=440).grid(row=9, column=0, columnspan=2, sticky='w', pady=16)
    auxiliary(pages['Workspaces'], text='Review workspace setup', command=lambda: stage('setup-workspaces')).grid(row=10, column=0, sticky='w')
    ttk.Label(workspace_page, text='Retained workspaces', style='Title.TLabel').pack(anchor='w')
    ttk.Label(workspace_page, text='Private operations may require authentication. Compress idle retains all data.').pack(anchor='w', pady=3)
    form = ttk.Frame(workspace_page); form.pack(fill='x')
    workspace_vars = {}
    for row, (key, label, default) in enumerate((('root', 'Cache root', OPTIONS['root'][0]), ('name', 'Workspace name (from List)', ''), ('profile', 'Profile (empty selects current)', ''), ('compression', 'Compression', 'xz'), ('idle_seconds', 'Idle age in seconds', '3600'), ('max_bytes', 'Cleanup budget in bytes', ''))):
        ttk.Label(form, text=label).grid(row=row, column=0, sticky='w', padx=(0, 16), pady=1)
        workspace_vars[key] = tk.StringVar(app, value=default)
        field = ttk.Combobox(form, textvariable=workspace_vars[key], values=('xz', 'zstd'), state='readonly') if key == 'compression' else ttk.Entry(form, textvariable=workspace_vars[key])
        field.grid(row=row, column=1, sticky='ew')
    form.columnconfigure(1, weight=1)
    toolbar = ttk.Frame(workspace_page); toolbar.pack(fill='x', pady=4)
    toolbar.columnconfigure(tuple(range(6)), weight=1)
    cleanup_bar = ttk.Frame(workspace_page); cleanup_bar.pack(fill='x', pady=(0, 8))
    results = ttk.Frame(workspace_page)
    results.pack(fill='both', expand=True)
    output = tk.Text(results, wrap='word', height=1, state='disabled')
    scroll = ttk.Scrollbar(results, command=output.yview)
    output.configure(yscrollcommand=scroll.set)
    scroll.pack(side='right', fill='y')
    output.pack(fill='both', expand=True)
    cleanup_plan = None
    def operation(action):
        nonlocal cleanup_plan
        if busy: return
        apply = action == 'apply-prune'
        if apply: action = 'prune'
        keys = ['root']
        if action in ('status', 'pack', 'unpack'): keys += ['name', 'profile']
        if action in ('list', 'storage', 'gc'): keys.append('name')
        if action in ('pack', 'gc'): keys.append('compression')
        if action == 'gc': keys.append('idle_seconds')
        if action == 'prune': keys += ['max_bytes', 'idle_seconds', 'name']
        request = {key: workspace_vars[key].get() for key in keys}
        request['action'] = action
        if apply:
            if not cleanup_plan or cleanup_plan[0] != request:
                status.set('Preview this cleanup before applying.')
                return
            plan = cleanup_plan[1]
            if not plan['selected']:
                status.set('No eligible profiles selected.')
                return
            if not messagebox.askyesno('Confirm permanent deletion',
                                       f"Delete the {len(plan['selected'])} archived profiles marked DELETE?"):
                status.set('Cleanup cancelled.')
                return
            request['apply_review'] = plan['review_id']
        cleanup_plan = None
        if action in ('status', 'pack', 'unpack') and not request['name']:
            status.set('Enter a workspace name from Refresh / List.'); return
        def done(result):
            nonlocal cleanup_plan
            if action == 'prune' and not apply:
                plan = json.loads(result)
                cleanup_plan = request, plan
                result = cleanup_preview(plan)
            output.configure(state='normal'); output.delete('1.0', 'end'); output.insert('1.0', result.strip() or ('No workspaces found.' if action == 'list' else 'Operation completed without output.')); output.configure(state='disabled')
        background(lambda: workspace(request), done)
    for column, (label, action) in enumerate((('Refresh / List', 'list'), ('Storage', 'storage'), ('Status', 'status'), ('Pack', 'pack'), ('Unpack', 'unpack'), ('Compress idle', 'gc'))):
        auxiliary(toolbar, width=-1, text=label, command=lambda a=action: operation(a)).grid(row=0, column=column, sticky='ew')
    for label, action in (('Preview cleanup', 'prune'), ('Apply reviewed cleanup', 'apply-prune')):
        auxiliary(cleanup_bar, text=label, command=lambda a=action: operation(a)).pack(side='left', padx=(0, 8))
    def tab_changed(event=None):
        if busy and controller.pending:
            tabs.select(review)
            return
        if controller.pending and str(tabs.select()) != str(review):
            controller.pending = None
            write_preview('')
            controls()
    tabs.bind('<<NotebookTabChanged>>', tab_changed)
    table.bind('<<TreeviewSelect>>', selection)
    query.trace_add('write', search_changed); scope.trace_add('write', refresh)
    search.bind('<Return>', refresh)
    auxiliary(filters, text='Search', command=refresh).grid(row=0, column=0, sticky='ew')
    auxiliary(filters, text='Clear', command=lambda: (query.set(''), refresh())).grid(row=0, column=1, sticky='ew')
    auxiliary(filters, text='Clear selection', command=lambda: selection(clear_all=True)).grid(row=1, column=0, sticky='ew')
    def reload_catalog():
        if busy: return
        if permit_discard():
            clear(); background(backend.discover, loaded, 'Refreshing package catalog...')
    auxiliary(filters, text='Refresh catalog', command=reload_catalog).grid(row=1, column=1, sticky='ew')
    holder.pack(fill='both', expand=True)
    cpu_limit = available_cpus()
    cpu_button = ttk.Button(pages['Performance'], text=f'Set {cpu_limit} jobs',
                            command=lambda: (inherits['jobs'].set(False), variables['jobs'].set(str(cpu_limit))))
    cpu_button.grid(row=3, column=1, sticky='e')
    app.bind('<Control-f>', lambda event: search.focus_set())
    app.protocol('WM_DELETE_WINDOW', lambda: app.destroy() if not busy and permit_discard() else None)
    app.manager = dict(table=table, variables=variables, inherits=inherits, tabs=tabs, pages=pages, review=review, stage=stage, back=back, clear=clear, commit=commit, controller=controller, query=query, navigation=navigation, workspace_vars=workspace_vars, count=count, preview=preview, output=output, operation=operation, error=error, hint=hint)
    controls()
    def destroyed(event):
        if event.widget is app:
            for timer in app.tk.splitlist(app.tk.call('after', 'info')): app.after_cancel(timer)
    app.bind('<Destroy>', destroyed)
    app.after(0, lambda: background(backend.discover, loaded, 'Loading package catalog...'))
    app.mainloop()

def available_cpus():
    try:
        available = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        available = getattr(os, 'process_cpu_count', os.cpu_count)() or 1
    # Match Direct's Linux policy, including tighter ancestor limits.
    root = Path('/sys/fs/cgroup')
    limits = {(root, True)}
    try:
        for line in Path('/proc/self/cgroup').read_text().splitlines():
            _, controllers, path = line.split(':', 2)
            if controllers and 'cpu' not in controllers.split(','):
                continue
            base = root if not controllers else root / ('cpu' if (root / 'cpu').is_dir() else 'cpu,cpuacct')
            if path.startswith('/') and '..' not in Path(path).parts:
                directory = base
                limits.add((directory, not controllers))
                for part in Path(path.lstrip('/')).parts:
                    directory /= part
                    limits.add((directory, not controllers))
    except (OSError, ValueError):
        pass
    for directory, unified in limits:
        try:
            if unified:
                quota, period = (directory / 'cpu.max').read_text().split()
            else:
                quota = (directory / 'cpu.cfs_quota_us').read_text()
                period = (directory / 'cpu.cfs_period_us').read_text()
            if quota != 'max' and int(quota) > 0 and int(period) > 0:
                available = min(available, math.ceil(int(quota) / int(period)))
        except (OSError, ValueError):
            pass
    return max(1, available)


def tui(backend):
    try:
        import curses
    except ImportError as error:
        raise RuntimeError('install Python curses / enable the tui USE flag') from error
    from concurrent.futures import ThreadPoolExecutor
    controller = Controller(backend)
    def run(screen):
        selected, index, query, message, scope = set(), 0, '', '', 'all'
        def work(function):
            screen.erase()
            screen.addnstr(0, 0, 'Working... please wait', max(1, screen.getmaxyx()[1]-1))
            screen.refresh()
            return executor.submit(function).result()
        information = work(backend.discover)
        def wrapped(text, width):
            for line in text.splitlines():
                yield from textwrap.wrap(line, max(1, width-1), drop_whitespace=False) or ['']

        def ask(prompt):
            screen.clear()
            h, w = screen.getmaxyx()
            lines = list(wrapped(prompt, w))[:max(0, h-1)]
            for row, line in enumerate(lines):
                screen.addstr(row, 0, line)
            curses.echo()
            try:
                return screen.getstr(len(lines), 0).decode()
            finally:
                curses.noecho()
        def pager(text):
            offset, width = 0, None
            while True:
                screen.erase()
                h, w = screen.getmaxyx()
                if width != w:
                    width = w
                    lines = list(wrapped(text, w))
                    offset = min(offset, max(0, len(lines)-1))
                for n, line in enumerate(lines[offset:offset+max(1,h-2)]):
                    screen.addnstr(n, 0, line, max(1,w-1))
                screen.addnstr(h-1, 0, 'Up/Down scroll; Enter returns', max(1,w-1))
                key = screen.getch()
                if key in (10, 13, 27): return
                if key == curses.KEY_DOWN: offset = min(max(0,len(lines)-1),offset+1)
                if key == curses.KEY_UP: offset = max(0,offset-1)
        previous_filter, visible = None, []
        while True:
            if previous_filter != (query, scope):
                visible = visible_packages(information, query, scope)
                previous_filter = (query, scope)
            index = max(0, min(index, len(visible)-1))
            screen.erase()
            height, width = screen.getmaxyx()
            keys = ['Openmktr: arrows move  Space select  / search  f filter  c configure  a adopt',
                    'd disable w setup x caches r review s save z discard R reload ? help q quit']
            header = list(wrapped('\n'.join(keys), width))[:max(0, height-2)]
            room = max(1, height-len(header)-1)
            start = max(0, index-room+1)
            for n, line in enumerate(header):
                screen.addnstr(n, 0, line, max(1, width-1))
            for n, p in enumerate(visible[start:start+room]):
                line = ('> ' if visible[index] == p else '  ') + ('[x] ' if p in selected else '[ ] ') + p + ' [' + information[p]['state'] + ']'
                screen.addnstr(len(header)+n, 0, line, max(1, width-1))
            screen.addnstr(height-1, 0, message, max(1, width-1))
            key = screen.getch()
            try:
                if key == curses.KEY_DOWN: index += 1
                elif key == curses.KEY_UP: index -= 1
                elif key == ord(' ') and visible: selected.symmetric_difference_update([visible[index]])
                elif key == ord('/'): query = ask('Search category/package:')
                elif key == ord('f'):
                    scope = ask('Filter: all, installed, available, configured')
                    if scope not in ('all', 'installed', 'available', 'configured'): scope = 'all'
                elif key in (ord('c'), ord('a'), ord('d'), ord('w')):
                    action = {ord('c'):'configure', ord('a'):'adopt', ord('d'):'disable', ord('w'):'setup-workspaces'}[key]
                    values = {}
                    if action in ('configure', 'adopt'):
                        initial = controller.initial_settings(sorted(selected), information)
                        order = ['mode', 'jobs', 'load', 'strict', 'graph', 'recursive_cache',
                                 'enabled_graph_optimizations', 'disabled_graph_optimizations',
                                 'build_stats', 'regen_debug', 'workspace', 'root']
                        for name in order:
                            _, kind, help_text = OPTIONS[name]
                            current = initial[name] if initial[name] is not None else '<mixed>'
                            extra = ' Type inherit to clear.' if name in ('jobs', 'load') else ''
                            if name == 'jobs': extra += ' Type cpus for available CPUs.'
                            if current == '':
                                current = 'inherited' if name in ('jobs', 'load') else 'none'
                            value = ask(f'{name}: {kind} (current {current}, Enter keeps).{extra}\n{help_text}')
                            if value == 'cpus' and name == 'jobs': value = str(available_cpus())
                            if value:
                                values[name] = option_value(name, value)
                    controller.stage(action, sorted(selected), values)
                    message = 'Staged. Press r to review, then s to save.'
                elif key == ord('x'):
                    action = ask('Workspace action: list, status, storage, pack, unpack, gc, prune')
                    request = dict(action=action)
                    if action in ('status', 'pack', 'unpack'):
                        request['name'] = ask('Workspace name:')
                        request['profile'] = ask('Profile (empty = current):')
                    if action in ('gc', 'list', 'storage'):
                        request['name'] = ask('Workspace name (Enter for all)')
                    if action in ('pack', 'gc'): request['compression'] = ask('Compression: xz or zstd') or 'xz'
                    if action in ('gc', 'prune'): request['idle_seconds'] = ask('Idle seconds (default 3600):') or 3600
                    if action == 'prune':
                        request['root'] = ask('Cache root (Enter for default)') or OPTIONS['root'][0]
                        request['name'] = ask('Workspace name (Enter for all)')
                        request['max_bytes'] = ask('Cleanup budget in bytes')
                        plan = json.loads(work(lambda: workspace(request)))
                        pager(cleanup_preview(plan))
                        if not plan['selected'] or ask('Type DELETE to remove the reviewed archives permanently') != 'DELETE':
                            continue
                        request['apply_review'] = plan['review_id']
                    pager(work(lambda: workspace(request)) or 'Operation completed without output.')
                elif key == ord('r'):
                    pager(diff(controller.pending) if controller.pending else 'No pending edits.')
                    controller.reviewed = True
                elif key in (ord('s'), ord('R')):
                    if key == ord('s'):
                        if not controller.pending or not controller.reviewed: raise RuntimeError('Press r to review before saving')
                        work(controller.save)
                        message = 'Saved.'
                    else:
                        if controller.pending and ask('Discard pending edits and refresh? type yes:') != 'yes':
                            continue
                        controller.pending = None
                        message = 'Catalog refreshed.'
                    information = work(backend.discover)
                    selected.intersection_update(information)
                    previous_filter = None
                elif key == ord('?'): pager('\n'.join(k + ': ' + v[2] for k, v in OPTIONS.items()))
                elif key == ord('z'):
                    if ask('Discard pending edits? type yes:') == 'yes':
                        controller.pending = None
                        message = 'Discarded.'
                elif key == ord('q'):
                    if not controller.pending or ask('Discard pending edits? type yes:') == 'yes': return
            except (RuntimeError, ValueError, OSError) as error:
                message = str(error).strip() or type(error).__name__ + ': operation failed'
    with ThreadPoolExecutor(max_workers=1) as executor:
        curses.wrapper(run)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('packages', 'show', 'trial', 'configure', 'disable', 'adopt', 'setup-workspaces', 'workspaces', 'tui', 'gui', 'recover', '_apply', '_workspace'))
    parser.add_argument('packages', nargs='*')
    parser.add_argument('--json', action='store_true')
    parser.add_argument('--source', type=Path, help='trusted prepared source directory for trial')
    parser.add_argument('--phase', action='append', metavar='PHASE=TARGET', help='trial adapter invocation, repeatable')
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--search', default='')
    parser.add_argument('--filter', choices=('all', 'installed', 'available', 'configured'), default='all')
    parser.add_argument('--set', action='append', default=[], metavar='OPTION=VALUE')
    parser.add_argument('--workspace-action', choices=('list', 'status', 'pack', 'unpack', 'gc', 'storage', 'prune'), default='list')
    parser.add_argument('--max-bytes', type=int)
    parser.add_argument('--apply-review', help='delete only the archived profiles from this reviewed cleanup ID')
    parser.add_argument('--name')
    parser.add_argument('--profile')
    parser.add_argument('--root', default='/var/cache/openmktr/workspaces')
    parser.add_argument('--compression', choices=('xz', 'zstd'), default='xz')
    parser.add_argument('--idle-seconds', type=float, default=3600)
    args = parser.parse_args()
    if args.dry_run and args.action == 'workspaces' and args.workspace_action in ('pack', 'unpack', 'gc'):
        parser.error('--dry-run cannot preview workspace changes. Use list, status or storage to inspect the cache.')
    if args.action == 'trial' and (not args.source or len(args.packages) != 1 or args.dry_run):
        parser.error('trial requires one package and --source, and runs builds on a disposable copy')
    if args.action != 'trial' and (args.source or args.phase):
        parser.error('--source and --phase require trial')
    if args.apply_review is not None and (args.action != 'workspaces' or args.workspace_action != 'prune' or args.dry_run):
        parser.error('--apply-review requires workspaces --workspace-action prune without --dry-run')
    backend = None if args.action in ('workspaces', '_workspace') else Backend()
    if args.action == '_workspace':
        if os.geteuid() != 0: raise RuntimeError('workspace helper requires root')
        print(workspace(json.loads(sys.stdin.read(65536)), elevate=False), end='')
    elif args.action == 'recover':
        if os.geteuid() != 0:
            raise RuntimeError('run omktr-manager recover with administrative privileges')
        backend.recover()
    elif args.action == '_apply':
        if os.geteuid() != 0:
            raise RuntimeError('privileged helper requires root')
        plan = json.loads(sys.stdin.read(1024*1024))
        if plan.get('action') not in ('configure', 'disable', 'adopt', 'setup-workspaces'):
            raise ValueError('invalid helper action')
        backend.apply(plan)
    elif args.action in ('gui', 'tui'):
        (gui if args.action == 'gui' else tui)(backend)
    elif args.action == 'workspaces':
        result = workspace(dict(action=args.workspace_action, root=args.root, name=args.name,
                                profile=args.profile, compression=args.compression, idle_seconds=args.idle_seconds,
                                max_bytes=args.max_bytes, apply_review=args.apply_review))
        if args.workspace_action == 'prune' and not args.json and not args.apply_review:
            plan = json.loads(result)
            print(cleanup_preview(plan))
            print('Review ID', plan['review_id'])
        else:
            print(result, end='')
    elif args.action in ('packages', 'show'):
        snapshot = backend.snapshot()
        if args.action == 'show':
            result = [snapshot.show(p) for p in args.packages]
        else:
            result = []
            query = args.search.lower()
            for row in backend.portage.packages():
                if query not in row['package'].lower(): continue
                if args.filter in ('installed', 'available') and not row[args.filter]: continue
                info = snapshot.show(row['package'])
                if args.filter == 'configured' and info['state'] == 'disabled': continue
                result.append({**row, **info})
        print(json.dumps(result, indent=2) if args.json else '\n'.join(r['package'] + ': ' + r['state'] for r in result))
    else:
        values = {}
        for item in args.set:
            name, value = item.split('=', 1)
            if name not in OPTIONS: raise ValueError('unknown option: ' + name)
            if type(OPTIONS[name][0]) is bool:
                if value not in ('true', 'false'): raise ValueError('boolean must be true or false')
                value = value == 'true'
            values[name] = value
        if args.action == 'trial':
            result = trial(backend, args.packages[0], values, args.source, args.phase)
            print(json.dumps(result, indent=2))
            if result['phases'][-1]['exit']:
                raise SystemExit(1)
            return
        if args.action != 'setup-workspaces' and not args.packages:
            parser.error('select at least one package')
        plan = backend.setup({'root': args.root}) if args.action == 'setup-workspaces' else backend.plan(args.action, args.packages, values)
        print(diff(plan), end='')
        if not args.dry_run: save(backend, plan)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, RuntimeError, OSError, KeyError, subprocess.SubprocessError) as error:
        print('omktr-manager: ' + str(error), file=sys.stderr)
        sys.exit(1)

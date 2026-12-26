#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Portable manager checks; no Portage installation required."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('manager', Path(__file__).resolve().parents[1] / 'tools/omktr_manager.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

class FakePortage:
    def atom(self, value):
        if '/' not in value or any(c in value for c in '\n\r '):
            raise ValueError('invalid atom')
        return value
    def packages(self):
        return [dict(package='cat/pkg', installed=True, available=True)]
    def matcher(self, package):
        return lambda atom: self.matches(atom, package)
    def matches(self, atom, package):
        return atom == package or atom == '*/*'

class ManagerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.backend = m.Backend(self.root, FakePortage())
    def apply(self, action='configure', packages=None, values=None):
        plan = self.backend.plan(action, packages or ['cat/pkg'], values or {})
        self.backend.apply(plan)
        return plan
    def test_snapshot_retains_environment_errors_per_package(self):
        (self.root / 'env').mkdir()
        (self.root / 'env/custom').symlink_to('/dev/null')
        (self.root / 'package.env').write_text('other/removed custom\n')
        snapshot = self.backend.snapshot()
        self.assertEqual(snapshot.catalog_info('cat/pkg')['state'], 'disabled')
        affected = snapshot.catalog_info('other/removed')
        self.assertEqual(affected['state'], 'indeterminate')
        self.assertIn('symlink', affected['effective_error'])
        (self.root / 'env/custom').unlink()
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        self.assertEqual(snapshot.catalog_info('other/removed')['state'], 'indeterminate')
        self.assertEqual(self.backend.snapshot().catalog_info('other/removed')['state'], 'disabled')

    def test_workspace_dry_run_never_dispatches_mutations(self):
        from unittest import mock
        for action in ('gc', 'unpack', 'pack'):
            args = ['omktr --portage', 'workspaces', '--workspace-action', action, '--dry-run']
            with mock.patch('sys.argv', args), mock.patch.object(m, 'workspace') as helper, \
                 mock.patch('sys.stderr'), self.assertRaises(SystemExit) as result:
                m.main()
            self.assertEqual(result.exception.code, 2)
            helper.assert_not_called()

    def test_cpu_shortcut_honours_quota_and_affinity(self):
        from unittest import mock
        for quota, limit in [('250000 100000', 3), ('max 100000', 16), ('bad', 16), ('2000000 100000', 16)]:
            with mock.patch.object(m.os, 'sched_getaffinity', return_value=range(16)), \
                 mock.patch.object(Path, 'read_text', return_value=quota):
                self.assertEqual(m.available_cpus(), limit)

    def test_automatic_build_settings(self):
        for option in ('graph', 'enabled_graph_optimizations',
                       'disabled_graph_optimizations', 'recursive_cache'):
            with self.assertRaises(ValueError):
                m.settings({option: 'off'})
        self.assertNotIn('GRAPH_OPTIMIZATIONS', m.environment({}))

    def test_upgrade_managed_environment_on_reviewed_save(self):
        self.apply()
        path, = (self.root / 'env').iterdir()
        # Captured from the last manager with configurable graph settings.
        previous = """# SPDX-License-Identifier: MPL-2.0
# settings: {"build_stats": true, "disabled_graph_optimizations": "recursive", "enabled_graph_optimizations": "depfiles,monitor", "graph": "off", "jobs": "2", "load": "", "mode": "ninja", "recursive_cache": true, "regen_debug": false, "root": "/var/cache/openmktr/workspaces", "strict": true, "workspace": false}
export MAKE="/usr/bin/omktr-portage"
export OMKTR_PORTAGE_MODE="ninja"
export OMKTR_PORTAGE_GRAPH_OPTIMIZATIONS="off"
export OMKTR_PORTAGE_RECURSIVE_CACHE="1"
export OMKTR_PORTAGE_STRICT_COMPAT="1"
MAKEOPTS="${MAKEOPTS} -j2"
export OMKTR_PORTAGE_ENABLED_GRAPH_OPTIMIZATIONS="depfiles,monitor"
export OMKTR_PORTAGE_DISABLED_GRAPH_OPTIMIZATIONS="recursive"
export OMKTR_PORTAGE_BUILD_STATS="1"
export OMKTR_PORTAGE_REGEN_DEBUG="0"
"""
        path.write_text(previous)
        info = self.backend.show('cat/pkg')
        self.assertEqual(info['state'], 'managed')
        values = m.settings(dict(mode='ninja', jobs='2', build_stats=True, strict=True))
        self.assertEqual(info['settings'], values)
        plan = self.backend.plan('configure', ['cat/pkg'], {})
        self.assertEqual(path.read_text(), previous)
        self.assertEqual(list(plan['changes'].values()),
                         [dict(before=previous, after=m.environment(values))])
        for edited in (previous + 'export MAKE=/custom\n',
                       previous.replace('depfiles,monitor', 'unsupported'),
                       previous.replace('CACHE="1"', 'CACHE="0"')):
            path.write_text(edited)
            self.assertEqual(self.backend.show('cat/pkg')['state'], 'indeterminate')
            with self.assertRaises(RuntimeError):
                self.backend.apply(plan)
            self.assertEqual(path.read_text(), edited)
        path.write_text(previous)
        self.backend.apply(plan)
        self.assertFalse(self.apply()['changes'])
        path.write_text(previous)
        self.apply('disable')
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'disabled')
        self.apply()
        self.assertEqual(path.read_text(), m.environment({}))

    def test_adopt_previous_example_only_if_unmodified(self):
        (self.root / 'env').mkdir()
        path = self.root / 'env/openmktr-ninja'
        example = 'export MAKE="/usr/bin/omktr-portage"\nexport OMKTR_PORTAGE_MODE="ninja"\n'
        (self.root / 'package.env').write_text('cat/pkg openmktr-ninja\n')
        path.write_text(example + 'MAKEOPTS="-j4"\n')
        with self.assertRaises(RuntimeError):
            self.apply('adopt')
        path.write_text(example)
        self.apply('adopt')
        self.assertEqual(self.backend.show('cat/pkg')['settings']['mode'], 'ninja')
        self.assertEqual(path.read_text(), example)

    def test_snapshot_large_catalog_and_external_edit(self):
        from unittest import mock
        (self.root / 'package.env').write_text('cat/pkg custom\n')
        (self.root / 'env').mkdir()
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        for count in (1000, 10000, 30000):
            with self.subTest(count=count), mock.patch.object(self.backend, 'read', wraps=self.backend.read) as read:
                snapshot = self.backend.snapshot()
                for index in range(count): snapshot.show(f'cat/pkg{index}')
                self.assertEqual(read.call_count, 2)
        snapshot = self.backend.snapshot()
        self.assertEqual(snapshot.show('cat/pkg')['state'], 'disabled')
        (self.root / 'env/custom').write_text('export MAKE=/usr/libexec/openmktr/omktr-portage\n')
        self.assertEqual(snapshot.show('cat/pkg')['state'], 'disabled')
        self.assertEqual(self.backend.snapshot().show('cat/pkg')['state'], 'indeterminate')

    def test_overlapping_atoms_query_each_portage_tree_once(self):
        from unittest import mock
        portage = m.Portage.__new__(m.Portage)
        portage.module = mock.Mock()
        portage.atom = FakePortage().atom
        portage.module.match_from_list.return_value = ['cat/pkg-1']
        portage.db = {name: mock.Mock() for name in ('vartree', 'porttree')}
        for tree in portage.db.values():
            tree.dbapi.match.return_value = ['cat/pkg-1']
        (self.root / 'package.env').write_text('>=cat/pkg-1 custom\ncat/pkg custom\n<cat/pkg-2 custom\n')
        (self.root / 'env').mkdir()
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        snapshot = m.Backend(self.root, portage).snapshot()
        info = snapshot.show('cat/pkg')
        self.assertEqual([row['line'] for row in info['entries']], [1, 2, 3])
        self.assertEqual(info['state'], 'disabled')
        for tree in portage.db.values():
            tree.dbapi.match.assert_called_once_with('cat/pkg')

    def test_managed_diagnostics_and_external_edits(self):
        import hashlib
        values = m.settings({'jobs':'4'})
        name = m.PREFIX + hashlib.sha256(b'cat/pkg').hexdigest()[:24]
        (self.root / 'env').mkdir()
        path = self.root / 'env' / name
        path.write_text(m.environment(values))
        (self.root / 'package.env').write_text('cat/pkg ' + name + '\n')
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'managed')
        self.apply(values={'build_stats':True, 'regen_debug':True})
        info = self.backend.show('cat/pkg')
        self.assertTrue(info['settings']['regen_debug'])
        self.assertTrue(info['settings']['build_stats'])
        path.write_text(path.read_text() + '# custom edit\n')
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'indeterminate')
        with self.assertRaises(ValueError): m.settings({'disabled_graph_optimizations':'unknown'})

    def test_batch_and_idempotency(self):
        self.apply(packages=['cat/a', 'cat/b'])
        self.assertEqual(self.backend.show('cat/a')['state'], 'managed')
        self.assertFalse(self.backend.plan('configure', ['cat/a'], {})['changes'])

    def test_packages_and_batch_scan_configuration_once(self):
        import io
        import json
        from unittest import mock
        packages = ['cat/a', 'cat/b', 'cat/c']
        (self.root / 'env').mkdir()
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        (self.root / 'package.env').write_text('*/* custom\ncat/b custom\n')
        self.backend.portage.packages = lambda: [dict(package=p, installed=True, available=True) for p in packages]
        backend = m.Backend
        with (mock.patch.object(m, 'Backend', lambda root=self.root, portage=self.backend.portage: backend(root, portage)),
              mock.patch.object(backend, 'files', wraps=self.backend.files) as files,
              mock.patch('sys.argv', ['manager', 'packages', '--json']),
              mock.patch('sys.stdout', new_callable=io.StringIO) as output):
            m.main()
            files.assert_called_once()
        rows = json.loads(output.getvalue())
        self.assertEqual([row['package'] for row in rows], packages)
        self.assertEqual(rows[1]['entries'], self.backend.show('cat/b')['entries'])
        snapshot = self.backend.snapshot()
        with mock.patch.object(snapshot, 'show', wraps=snapshot.show) as show:
            snapshot.catalog_info('cat/b')
            show.assert_called_once_with('cat/b')
        with mock.patch.object(m.Backend, 'files', wraps=self.backend.files) as files:
            plan = self.backend.plan('configure', packages, {})
            files.assert_called_once()
        self.backend.apply(plan)
        self.assertFalse(self.backend.plan('configure', packages, {})['changes'])

    def test_preserve_and_disable(self):
        path = self.root / 'package.env'
        path.write_text('# personal\nother/pkg custom\n')
        self.apply()
        self.apply('disable')
        self.assertIn('# personal\nother/pkg custom\n', path.read_text())
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'disabled')
    def test_directory(self):
        (self.root / 'package.env').mkdir()
        self.apply()
        self.assertTrue((self.root / 'package.env/openmktr-manager').exists())
    def test_stale_plan(self):
        plan = self.backend.plan('configure', ['cat/pkg'], {})
        (self.root / 'package.env').write_text('# concurrent edit\n')
        with self.assertRaises(RuntimeError): self.backend.apply(plan)
    def test_injection(self):
        for values in ({'load':'1; touch /tmp/bad'}, {'root':'/var/cache/openmktr/../../etc'}, {'jobs':'0'}, {'strict':'true'}, {'workspace':True}):
            with self.subTest(values=values), self.assertRaises(ValueError): m.settings(values)
    def test_path_escape(self):
        with self.assertRaises(RuntimeError): self.backend.read('../outside')
    def test_conflict(self):
        (self.root / 'package.env').write_text('*/* custom\n')
        with self.assertRaises(RuntimeError): self.apply()
    def test_adoption(self):
        (self.root / 'env').mkdir()
        (self.root / 'env/openmktr-direct').write_text('export MAKE="/usr/libexec/openmktr/omktr-portage"\nexport OMKTR_PORTAGE_MODE="direct"\n')
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        (self.root / 'package.env').write_text('*/* custom\ncat/pkg custom openmktr-direct\n')
        self.apply('adopt')
        self.assertIn('cat/pkg custom\n', (self.root / 'package.env').read_text())
        self.assertTrue((self.root / 'env/openmktr-direct').exists())
        self.assertIn('*/* custom\n', (self.root / 'package.env').read_text())
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'managed')
    def test_interrupted_recovery_preserves_manual_changes(self):
        import json
        plan = self.backend.plan('configure', ['cat/pkg'], {})
        journal = self.root / '.openmktr-manager-transaction'
        journal.write_text(json.dumps(plan))
        (self.root / 'package.env').write_text('# intervening manual change\n')
        with self.assertRaises(RuntimeError): self.backend.recover()
        self.assertTrue(journal.exists())
        self.assertEqual((self.root / 'package.env').read_text(), '# intervening manual change\n')
    def test_recovery_of_partial_publication(self):
        import json
        plan = self.backend.plan('configure', ['cat/pkg'], {})
        journal = self.root / '.openmktr-manager-transaction'
        journal.write_text(json.dumps(plan))
        for relative, change in plan['changes'].items():
            path = self.root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(change['after'])
        self.backend.recover()
        self.assertFalse(journal.exists())
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'disabled')
    def test_modified_environment_is_not_overwritten(self):
        self.apply()
        path = next((self.root / 'env').iterdir())
        path.write_text(path.read_text() + 'export MAKE=/custom\n')
        with self.assertRaises(RuntimeError): self.apply()
    def test_helper_rejects_forged_changes(self):
        plan = self.backend.plan('configure', ['cat/pkg'], {})
        plan['changes']['../outside'] = dict(before='', after='bad')
        with self.assertRaises(RuntimeError): self.backend.apply(plan)
    def test_storage_report_never_elevates_a_prune_request(self):
        from unittest import mock
        with mock.patch.object(m.subprocess, "run") as command:
            command.return_value = mock.Mock(stdout="{}", returncode=0)
            self.assertEqual(m.workspace({"action": "storage"}, elevate=False), "{}")
            self.assertIn("storage", command.call_args.args[0])
            with self.assertRaises(ValueError):
                m.workspace({"action": "prune"}, elevate=False)
            self.assertEqual(command.call_count, 1)

    def test_manager_trial_is_disposable_and_records_phase_work(self):
        import os
        import shutil
        repo = Path(__file__).resolve().parents[1]
        prefix = self.root / 'prefix/bin'
        prefix.mkdir(parents=True)
        tool = Path(os.environ.get('OMKTR_BINARY', repo / 'omktr'))
        shutil.copy(tool, prefix / 'omktr')
        helper = prefix.parent / 'libexec/openmktr/workspace.py'
        helper.parent.mkdir(parents=True)
        adapter = helper.with_name('omktr-portage')
        shutil.copy(repo / 'packaging/gentoo/omktr-portage', adapter)
        shutil.copy(repo / 'tools/omktr_workspace.py', helper)
        for program in (adapter, helper):
            program.chmod(0o755)
        source = self.root / 'prepared'
        source.mkdir()
        (source / 'Makefile').write_text(
            'configure:\n\t@echo 7 > cfg\nall: app\napp: cfg\n\t@cp cfg app\n'
            'test:\n\t@test -e app\ninstall:\n\t@cp app "$(DESTDIR)/app"\n'
            'uninstall:\n\t@rm "$(DESTDIR)/app"\n')
        (self.root / 'bashrc').write_text(m.BEGIN + m.END)
        phases = ['configure=configure', 'compile=all', 'compile=all', 'test=test',
                  'install=install', 'remove=uninstall']
        for mode, workspace in (('direct', False), ('ninja', False), ('ninja', True)):
            report = m.trial(self.backend, 'cat/pkg', {'mode': mode, 'workspace': workspace},
                             source, phases, adapter)
            self.assertEqual([p['mode'] for p in report['phases']], ['direct', mode, mode, 'direct', 'direct', 'direct'])
            self.assertEqual([p['exit'] for p in report['phases']], [0] * len(phases))
            self.assertEqual(report['phases'][1]['changed_files'], 1)
            self.assertEqual(report['phases'][2]['changed_files'], 0)
            self.assertEqual(report['phases'][4]['staged_files'], 1)
            self.assertEqual(report['phases'][5]['staged_files'], 0)
            self.assertIn('+cat/pkg ', report['activation'])
            self.assertIn('-cat/pkg ', report['rollback'])
            self.assertEqual(bool(report['profile']), workspace)
            self.assertFalse(report['applied'])
            self.assertEqual(list(source.iterdir()), [source / 'Makefile'])
            self.assertFalse((self.root / 'package.env').exists())
        with self.assertRaises(ValueError):
            m.trial(self.backend, 'cat/pkg', {}, source, ['compile=-f'], adapter)
        (source / '.openmktr').mkdir()
        with self.assertRaises(ValueError):
            m.trial(self.backend, 'cat/pkg', {}, source, phases, adapter)

    def test_prune_requires_preview_identity_for_manager_apply(self):
        from unittest import mock
        args = dict(action='prune', max_bytes='20', idle_seconds=0, name='cat/pkg')
        with mock.patch.object(m.subprocess, 'run') as command:
            command.return_value = mock.Mock(stdout='{}', returncode=0)
            m.workspace(args, elevate=False)
            self.assertNotIn('--apply', command.call_args.args[0])
            m.workspace(dict(args, apply_review='a' * 64), elevate=False)
            self.assertEqual(command.call_args.args[0][-3:], ['--apply', '--review-id', 'a' * 64])
            for invalid in (dict(apply=True), dict(apply_review=''), dict(max_bytes=-1)):
                with self.assertRaises(ValueError):
                    m.workspace(args | invalid, elevate=False)

    def test_prune_screen_requires_explicit_confirmation(self):
        import json
        import types
        from unittest import mock
        plan = dict(limit_bytes=0, bytes_before=123, bytes_after=0, selected_allocated_bytes=4096,
                    minimum_bytes=0, within_limit=True, busy_packages=[], review_id='b' * 64,
                    selected=[dict(name='some/name', profile='first')],
                    profiles=[dict(name='some/name', profile='first', protected=[], bytes=123)])
        self.assertIn('DELETE', m.cleanup_preview(plan))
        for confirm in (b'', b'DELETE'):
            keys = iter([ord('x'), 10, *([10] if confirm else []), ord('q')])
            values = iter([b'prune', b'', b'', b'', b'0', confirm])
            screen = mock.Mock()
            screen.getmaxyx.return_value = (30, 120)
            screen.getch.side_effect = lambda: next(keys)
            screen.getstr.side_effect = lambda *args: next(values)
            fake = types.SimpleNamespace(KEY_DOWN=258, KEY_UP=259, echo=lambda: None,
                                         noecho=lambda: None, wrapper=lambda run: run(screen))
            requests = []
            def request(value):
                requests.append(value.copy())
                return json.dumps(plan)
            with mock.patch.dict('sys.modules', curses=fake), mock.patch.object(m, 'workspace', side_effect=request):
                m.tui(self.backend)
            self.assertNotIn('apply_review', requests[0])
            self.assertEqual(len(requests), 2 if confirm else 1)
            if confirm:
                self.assertEqual(requests[1]['apply_review'], plan['review_id'])


    def test_workspace_request_validation(self):
        for request in ({'action':'run'}, {'root':'/etc'}, {'command':'bad'}):
            with self.assertRaises(ValueError): m.workspace(request, elevate=False)
    def test_curses_search_select_review_and_failed_save(self):
        import types
        from unittest import mock
        keys = iter([ord('/'), ord(' '), ord('c'), ord('r'), 10, ord('s'), ord('q')])
        replies = iter([b'cat', *([b''] * len(m.OPTIONS)), b'yes'])
        screen = mock.Mock()
        screen.getmaxyx.return_value = (25, 100)
        screen.getch.side_effect = lambda: next(keys)
        screen.getstr.side_effect = lambda *args: next(replies)
        fake = types.SimpleNamespace(KEY_DOWN=258, KEY_UP=259, echo=lambda: None,
                                     noecho=lambda: None, wrapper=lambda run: run(screen))
        with mock.patch.dict('sys.modules', curses=fake), mock.patch.object(m, 'save', side_effect=RuntimeError('cancelled')) as save:
            m.tui(self.backend)
            save.assert_called_once()
            self.assertIsNotNone(save.call_args.args[1])
    def test_sparse_draft_reset_and_mixed_boolean(self):
        draft = m.SettingsDraft(dict(jobs=None, strict=None, mode='ninja'))
        draft.set('jobs', '4')
        draft.set('strict', False)
        draft.set('mode', 'ninja')
        self.assertEqual(draft.edits, dict(jobs='4', strict=False))
        draft.set('jobs', None)
        self.assertEqual(draft.edits, dict(strict=False))

    def test_harmless_inherited_environment_remains_manageable(self):
        (self.root / 'env').mkdir()
        (self.root / 'env/custom').write_text('CFLAGS="-O2"\n')
        (self.root / 'package.env').write_text('*/* custom\n')
        self.apply()
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'managed')
        self.apply(values={'jobs': '4'})
        self.apply('disable')
        self.assertEqual(self.backend.show('cat/pkg')['state'], 'disabled')
        self.assertIn('*/* custom\n', (self.root / 'package.env').read_text())

    def test_overlapping_activation_is_still_rejected(self):
        (self.root / 'env').mkdir()
        (self.root / 'env/openmktr-direct').write_text('export MAKE="/usr/libexec/openmktr/omktr-portage"\nexport OMKTR_PORTAGE_MODE="direct"\n')
        (self.root / 'package.env').write_text('*/* openmktr-direct\n')
        with self.assertRaises(RuntimeError): self.apply('adopt')
        self.assertNotIn(m.BEGIN, (self.root / 'package.env').read_text())

    def test_edit_initial_values_and_sparse_batch_overrides(self):
        self.apply(packages=['cat/a'], values={'mode':'ninja', 'strict':True, 'jobs':'8'})
        self.apply(packages=['cat/b'], values={'mode':'direct', 'jobs':'2'})
        controller = m.Controller(self.backend)
        self.backend.portage.packages = lambda: [dict(package='cat/a'), dict(package='cat/b')]
        information = self.backend.discover()
        initial = controller.initial_settings(['cat/a', 'cat/b'], information)
        self.assertIsNone(initial['mode'])
        self.assertIsNone(initial['strict'])
        self.assertEqual(controller.initial_settings(['cat/a'], information)['mode'], 'ninja')
        controller.stage('configure', ['cat/a','cat/b'], {'jobs':'4'})
        self.backend.apply(controller.pending)
        self.assertEqual(self.backend.show('cat/a')['settings']['mode'], 'ninja')
        self.assertTrue(self.backend.show('cat/a')['settings']['strict'])
        self.assertEqual(self.backend.show('cat/b')['settings']['mode'], 'direct')

    def test_adoption_initial_settings_preserve_manual_ninja(self):
        (self.root / 'env').mkdir()
        (self.root / 'env/openmktr-ninja').write_text('export MAKE="/usr/libexec/openmktr/omktr-portage"\nexport OMKTR_PORTAGE_MODE="ninja"\n')
        (self.root / 'package.env').write_text('cat/pkg openmktr-ninja\n')
        controller = m.Controller(self.backend)
        self.assertEqual(controller.initial_settings(['cat/pkg'], self.backend.discover())['mode'], 'ninja')
        controller.stage('adopt', ['cat/pkg'], {})
        self.backend.apply(controller.pending)
        self.assertEqual(self.backend.show('cat/pkg')['settings']['mode'], 'ninja')

    def test_failed_save_retains_pending(self):
        c = m.Controller(self.backend)
        c.stage('configure', ['cat/pkg'], {})
        old = m.save
        def fail(*args): raise RuntimeError('authentication cancelled')
        m.save = fail
        try:
            with self.assertRaises(RuntimeError): c.save()
            self.assertIsNotNone(c.pending)
        finally: m.save = old

if __name__ == '__main__': unittest.main()

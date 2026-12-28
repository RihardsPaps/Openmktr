#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Differential graph-change tests for the explicit resolved-record experiment."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from graph_features import ALL_FEATURES

BINARY = Path(os.environ.get('OMKTR_BINARY', Path(__file__).resolve().parents[1] / 'omktr')).resolve()

def cache_fields(data):
    import struct
    result = []
    while data:
        size = struct.unpack('<Q', data[:8])[0]
        if size > len(data) - 8:
            raise ValueError('truncated cache')
        result.append(data[8:8 + size])
        data = data[8 + size:]
    return result

def resolved_snapshot(path):
    wrapper = cache_fields(path.read_bytes())
    payload = cache_fields(wrapper[2])
    if payload[0] == b'resolved-store-v3':
        directory = path.resolve().parent
        prefix = path.name
        dictionary = b''.join(cache_fields((directory / (prefix + '.chunk-c-' + n.decode())).read_bytes())[2]
                              for n in cache_fields(payload[3]))
        records = b''.join(cache_fields((directory / (prefix + '.chunk-q-' + n.decode())).read_bytes())[2]
                           for n in cache_fields(payload[4]))
        payload = [b'resolved-store-v2', payload[1], payload[2], dictionary, *cache_fields(records)]
    if payload[0] != b'resolved-store-v2':
        raise ValueError('unknown cache format')
    return wrapper, payload

class ResolvedSubgraphs(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='omktr-resolved-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.sequence = 0

    def command(self, args, check=True):
        result = subprocess.run([str(x) for x in args], cwd=self.root, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        if check:
            self.assertEqual(result.returncode, 0, result.stdout)
        return result

    def generate(self, mode='reuse', extra=()):
        self.sequence += 1
        stats = self.root / f'stats-{self.sequence}.jsonl'
        self.command([BINARY, '--emit-ninja=.', '--no-cache', *ALL_FEATURES,
                      f'--internal-resolved-subgraphs={mode}', f'--stats-json={stats}', *extra])
        records = [json.loads(x) for x in stats.read_text().splitlines()]
        self.counters = {k: v for r in records for k, v in r['counters'].items()}
        self.command(['ninja', '-j4', '-f', 'build.ninja'])
        return self.counters

    def write(self, text):
        (self.root / 'Makefile').write_text(text)

    def fixture(self, n=20):
        (self.root / 'input').write_text('source')
        self.text = 'VALUE = old\n.PHONY: all\nall: ' + ' '.join(f'o{i}' for i in range(n)) + '\n'
        self.text += ''.join(f'o{i}: input\n\t@printf "%s" "$(VALUE) $+" > $@\n' for i in range(n))
        self.write(self.text)

    def count(self, name):
        return self.counters.get('resolved.' + name, 0)

    def test_graph_edit_sequences_and_authoritative_avoidance(self):
        self.fixture(100)
        self.generate()
        self.assertEqual(self.count('bypasses'), 0)
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 100)
        before = (self.root / 'o99').stat().st_mtime_ns
        # Actual recipe edit; unchanged targets keep their locations.
        changed = self.text.replace('"$(VALUE) $+" > $@', '"edit $+" > $@', 1)
        self.write(changed)
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 99)
        self.assertEqual((self.root / 'o0').read_text(), 'edit input')
        self.assertEqual((self.root / 'o99').stat().st_mtime_ns, before)
        # New root and required target, then remove it. Unreachable records drop.
        self.write(changed + '\n.PHONY: added\nall: added\nadded:\n')
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 99)
        self.write(changed)
        self.generate()
        self.assertEqual(self.count('retained'), 102)  # Includes the source query.
        # Prerequisite ordering/duplicates change automatic variables.
        (self.root / 'next').write_text('next')
        changed = changed.replace('o0: input', 'o0: next input next')
        self.write(changed)
        self.generate()
        self.assertEqual((self.root / 'o0').read_text(), 'edit next input next')
        # Global changes do not alter explicit resolution, but recipes must see them.
        self.write(changed.replace('VALUE = old', 'VALUE = new'))
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 100)
        self.assertEqual((self.root / 'o99').read_text(), 'new input')
        # Return to exactly the old observable values.
        self.write(changed)
        self.generate()
        self.assertEqual((self.root / 'o99').read_text(), 'old input')

    def test_shared_children_order_only_and_automatic_variables(self):
        for name in ['a', 'b', 'order']:
            (self.root / name).write_text(name)
        self.write('.PHONY: all\nall: x y\nx y: a b a | order\n'
                   '\t@printf "%s" "$<;$^;$+;$|;$@;$*" > $@\n')
        self.generate(extra=('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse'))
        expected = (self.root / 'x').read_text()
        self.generate(extra=('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse'))
        self.assertGreaterEqual(self.count('bypasses'), 2)
        self.assertGreater(self.count('done_hits'), 0)
        (self.root / 'x').unlink()
        self.generate(extra=('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse'))
        self.assertEqual((self.root / 'x').read_text(), expected)
        self.generate('off', extra=('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse'))
        (self.root / 'x').unlink()
        self.generate('off', extra=('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse'))
        self.assertEqual((self.root / 'x').read_text(), expected)

    def test_new_implicit_candidate_below_cached_parent(self):
        (self.root / 'x.in').write_text('a')
        text = '.PHONY: all\nall: outer\nouter: x.out\n\t@cp $< $@\n%.out: %.in\n\t@cp $< $@\n'
        self.write(text)
        self.generate()
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 1)
        self.write(text + 'x.out: x.in\n\t@printf new > $@\n')
        self.generate()
        self.assertEqual((self.root / 'outer').read_text(), 'new')

    def test_changed_query_equal_result_keeps_prepared_identity(self):
        import struct
        def fields(data):
            result = []
            while data:
                self.assertGreaterEqual(len(data), 8)
                size = struct.unpack('<Q', data[:8])[0]
                self.assertLessEqual(size, len(data) - 8)
                result.append(data[8:8 + size])
                data = data[8 + size:]
            return result
        def entry(target):
            wrapper, payload = resolved_snapshot(self.root / '.kati_resolved')
            self.assertEqual(payload[0], b'resolved-store-v2')
            for index in range(4, len(payload), 4):
                if payload[index].decode() == target:
                    return payload[index + 1], payload[index + 3]
            self.fail('missing reachable resolved record: ' + target)
        self.fixture(3)
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.generate(extra=extra)
        self.generate(extra=extra)
        previous_key, previous_result = entry('o1')
        # A real new declaration changes the rule query, while contributing
        # no prerequisites or commands to the exact observable resolved result.
        self.write(self.text + '\no1:\n')
        self.generate(extra=extra)
        key, result = entry('o1')
        self.assertNotEqual(key, previous_key)
        self.assertEqual(result, previous_result)
        self.assertGreaterEqual(self.count('authoritative'), 1)
        self.assertEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 3)
        self.assertEqual(self.counters.get('recipe_preparation.constructor_entries', 0), 0)
        self.assertEqual((self.root / 'o1').read_text(), 'old input')

    def test_lazy_bad_entry_is_local_miss_before_adoption(self):
        import struct
        def fields(data):
            result = []
            while data:
                size = struct.unpack('<Q', data[:8])[0]
                result.append(data[8:8 + size])
                data = data[8 + size:]
            return result
        def encode(values):
            return b''.join(struct.pack('<Q', len(x)) + x for x in values)
        self.fixture(30)
        self.generate()
        path = self.root / '.kati_resolved'
        wrapper, payload = resolved_snapshot(path)
        self.assertEqual(payload[0], b'resolved-store-v2')
        for index in range(4, len(payload), 4):
            if payload[index] == b'o10':
                payload[index + 2] = encode([b'event', b'broken observation'])
                break
        else:
            self.fail('entry missing')
        wrapper[2] = encode(payload)
        checksum = 14695981039346656037
        for byte in wrapper[2]:
            checksum = ((checksum ^ byte) * 1099511628211) & ((1 << 64) - 1)
        wrapper[1] = str(checksum).encode()
        # Replace advice, preserving the old snapshot's executable artifacts.
        # A caller-owned regular advice file is also a supported override.
        path.unlink()
        path.write_bytes(encode(wrapper))
        self.generate()
        self.assertEqual(self.count('corrupt_entry'), 1)
        self.assertGreaterEqual(self.count('bypasses'), 29)
        self.assertEqual((self.root / 'o10').read_text(), 'old input')

    def test_delta_chunks_deletion_and_pinned_reader(self):
        import fcntl
        self.fixture(1000)
        self.generate()
        old = (self.root / '.kati_resolved').resolve().parent
        old_chunks = {p.name: p.stat().st_ino for p in old.glob('.kati_resolved.chunk-*')}
        lease = (old / '.lease').open('a+')
        try:
            fcntl.flock(lease, fcntl.LOCK_SH)
            self.generate()
            self.assertGreater(self.counters.get('reuse.chunk.retained', 0), 40)
            self.write(self.text.replace('"$(VALUE) $+" > $@', '"edited $+" > $@', 1))
            self.generate()
            current = (self.root / '.kati_resolved').resolve().parent
            shared = sum((current / name).exists() and (current / name).stat().st_ino == inode
                         for name, inode in old_chunks.items())
            self.assertGreater(shared, 40)
            self.assertTrue((old / 'manifest').exists())
            # Remove one demanded producer and its declaration. New snapshots
            # must not retain that old target merely because its chunk was read.
            self.write(self.text.replace('o999 ', '').replace(' o999\n', '\n').replace(
                'o999: input\n\t@printf "%s" "$(VALUE) $+" > $@\n', ''))
            self.generate()
            _, payload = resolved_snapshot(self.root / '.kati_resolved')
            self.assertNotIn(b'o999', payload[4::4])
            self.assertTrue(old.exists())
            targets = self.command([BINARY, '--internal-pin-generation', old, 'ninja.sh', '-t', 'targets', 'all'])
            self.assertIn('o999:', targets.stdout)
        finally:
            fcntl.flock(lease, fcntl.LOCK_UN)
            lease.close()

    def test_vpath_alias_recipe_classification_invalidates_parent(self):
        (self.root / 'src').mkdir()
        (self.root / 'src' / 'alias').write_text('source')
        text = ('VPATH = src\n.PHONY: all\nall: out\nout: alias\n'
                '\t@printf "%s" "$<" > $@\nalias:\n\t@:\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertEqual((self.root / 'out').read_text(), 'src/alias')
        self.write(text.replace('\t@:\n', '\t@printf local > $@\n'))
        (self.root / 'out').unlink()
        self.generate(extra=extra)
        current = (self.root / 'out').read_text()
        (self.root / 'out').unlink()
        self.generate('off', extra=extra)
        self.assertEqual((self.root / 'out').read_text(), current)
        self.assertEqual(current, 'alias')

    def test_unconsumed_child_scope_does_not_change_parent_result(self):
        text = ('.PHONY: all\nall: parent\nparent: child\n\t@cp $< $@\n'
                'child: V = old\nchild:\n\t@printf "%s" "$(V)" > $@\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        def identity(target):
            _, payload = resolved_snapshot(self.root / '.kati_resolved')
            for index in range(4, len(payload), 4):
                if payload[index] == target.encode():
                    return payload[index + 3]
            self.fail('missing result')
        parent = identity('parent')
        child = identity('child')
        self.write(text.replace('V = old', 'V = new'))
        self.generate(extra=extra)
        self.assertEqual(identity('parent'), parent)
        self.assertNotEqual(identity('child'), child)
        self.assertEqual((self.root / 'parent').read_text(), 'new')
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 1)

    def test_unread_scope_binding_reuses_static_inputs_but_new_export_does_not(self):
        text = ('.PHONY: all\nall: out\nout: UNUSED = old\nout:\n'
                '\t@printf "%s" "literal $$UNUSED" > $@\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.write(text.replace('UNUSED = old', 'UNUSED = new'))
        self.generate(extra=extra)
        self.assertEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 1)
        self.assertEqual((self.root / 'out').read_text(), 'literal ')
        self.write(text.replace('UNUSED = old', 'export UNUSED = new'))
        (self.root / 'out').unlink()
        self.generate(extra=extra)
        self.assertEqual((self.root / 'out').read_text(), 'literal new')
        self.assertEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 0)

    @unittest.skipUnless(os.path.exists('/proc/self/fd'), 'Linux fault interposition')
    def test_failed_chunk_publication_preserves_old_coherent_reader(self):
        import fcntl
        library = self.root / 'faults.so'
        source = Path(__file__).with_name('generation_faults.c')
        self.command(['clang', '-std=c17', '-O2', '-shared', '-fPIC', source, '-ldl', '-o', library])
        self.fixture(1000)
        self.generate()
        self.generate()
        old = (self.root / '.kati_resolved').resolve().parent
        graph = (old / 'build.ninja').read_bytes()
        lease = (old / '.lease').open('a+')
        fcntl.flock(lease, fcntl.LOCK_SH)
        try:
            for phase in ('chunk-sync', 'manifest-rename', 'manifest-sync', 'current-rename'):
                marker = self.root / (phase + '.marker')
                env = dict(os.environ, LD_PRELOAD=str(library),
                           OMKTR_TEST_GENERATION_FAULT=phase,
                           OMKTR_TEST_FAULT_MARKER=str(marker))
                failed = subprocess.run([str(BINARY), '--emit-ninja=.', '--no-cache', *ALL_FEATURES,
                                         '--internal-resolved-subgraphs=reuse'], cwd=self.root, env=env,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
                self.assertNotEqual(failed.returncode, 0, failed.stdout)
                self.assertEqual(marker.read_text(), phase)
                self.assertEqual((self.root / '.kati_resolved').resolve().parent, old)
                self.assertEqual((old / 'build.ninja').read_bytes(), graph)
                targets = self.command([BINARY, '--internal-pin-generation', old, 'ninja.sh', '-t', 'targets', 'all'])
                self.assertIn('o999:', targets.stdout)
        finally:
            fcntl.flock(lease, fcntl.LOCK_UN)
            lease.close()
        self.generate()
        self.assertEqual((self.root / 'o999').read_text(), 'old input')

    def test_immutable_child_program_and_changed_boundary_fallback(self):
        self.fixture(100)
        self.generate()
        self.generate()
        self.assertGreaterEqual(self.count('direct_adoptions'), 100)
        self.assertGreaterEqual(self.count('child_queries_not_recaptured'), 100)
        (self.root / 'src').mkdir()
        (self.root / 'src' / 'alias').write_text('source')
        text = ('VPATH = src\n.PHONY: all parent\nall: parent\nparent: alias\n'
                '\t@printf "%s" "$<" > result\nalias:\n\t@:\n')
        self.write(text)
        self.generate()
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'src/alias')
        self.write(text.replace('\t@:\n', '\t@printf local > $@\n'))
        self.generate()
        self.assertGreaterEqual(self.count('adoption_boundary_fallback'), 1)
        self.assertEqual((self.root / 'result').read_text(), 'alias')
        for _ in range(2):
            self.generate()
            self.assertEqual((self.root / 'result').read_text(), 'alias')
        self.assertGreaterEqual(self.count('direct_adoptions'), 1)

    def test_coherent_recipe_owner_refuses_corrupt_or_overridden_resolved_store(self):
        (self.root / 'input').write_text('source')
        self.write('SELECT = TEXT\nTEXT = $(shell cat input)\n.PHONY: all\nall: ' +
                   ' '.join(f'o{i}' for i in range(15)) + '\n' +
                   ''.join(f'o{i}: input\n\t@printf "%s" "$($(SELECT))" > $@\n' for i in range(15)))
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        for _ in range(3):
            self.generate(extra=extra)
        self.assertGreater(self.counters.get('recipe_preparation.coherent_keys', 0), 0)
        self.assertGreater(self.counters.get('recipe_preparation.bypasses', 0), 0)
        cache = self.root / '.kati_resolved'
        cache.unlink()
        cache.write_bytes(b'not a checked resolved generation')
        self.generate(extra=extra)
        self.assertGreater(self.counters.get('recipe_preparation.coherent_lookup_refused', 0), 0)
        self.assertEqual(self.counters.get('recipe_preparation.bypasses', 0), 0)
        self.assertEqual((self.root / 'o14').read_text(), 'source')
        self.generate(extra=extra)
        self.assertGreater(self.counters.get('recipe_preparation.bypasses', 0), 0)

    def test_new_rejected_rule_does_not_rename_unchanged_selected_instance(self):
        (self.root / 'x.src').write_text('data')
        # The selected declaration keeps its file/line while an earlier include
        # gains an unrelated implicit rule, shifting global selection ordinals.
        (self.root / 'earlier.mk').write_text('# initially no candidate\n')
        (self.root / 'selected.mk').write_text('%.out: %.src\n\t@cp $< $@\n')
        self.write('include earlier.mk selected.mk\n.PHONY: all\nall: x.out\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.generate(extra=extra)
        self.generate(extra=extra)
        def identity():
            _, payload = resolved_snapshot(self.root / '.kati_resolved')
            for index in range(4, len(payload), 4):
                if payload[index] == b'x.out':
                    return payload[index + 3]
            self.fail('missing implicit result')
        old = identity()
        (self.root / 'earlier.mk').write_text('unrelated%: missing%\n\t@printf unrelated > $@\n')
        self.generate(extra=extra)
        self.assertEqual(identity(), old)
        self.assertGreaterEqual(self.count('equal_recomputed'), 1)
        self.assertEqual((self.root / 'x.out').read_text(), 'data')

    def test_shadow_roundtrip(self):
        self.fixture()
        self.generate('shadow')
        self.generate('shadow')
        self.assertGreaterEqual(self.count('shadow_match'), 20)
        self.assertEqual(self.count('shadow_mismatch'), 0)
        self.assertEqual(self.count('bypasses'), 0)

    def test_corruption_and_failed_index_publication_fall_back(self):
        self.fixture()
        self.generate()
        cache = self.root / '.kati_resolved'
        self.assertTrue(cache.exists())
        cache.write_bytes(b'corrupt')
        self.generate()
        self.assertEqual(self.count('bypasses'), 0)
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 20)
        cache.unlink()
        cache.mkdir()
        self.generate()
        self.assertEqual(self.count('bypasses'), 0)
        self.assertEqual(self.count('save_failure'), 1)
        self.assertEqual((self.root / 'o19').read_text(), 'old input')

    def test_scope_wait_secondary_vpath_and_double_colon_refuse(self):
        cases = [
            'all: a .WAIT b\na b:\n\t@touch $@\n',
            '.SECONDEXPANSION:\nall: $$(info expansion)out\nout:\n\t@touch $@\n',
            'all::\n\t@touch result\n']
        for text in cases:
            with self.subTest(text=text):
                self.write(text)
                self.generate()
                self.generate()
                if '.SECONDEXPANSION' not in text:
                    self.assertEqual(self.count('bypasses'), 0)
                if '.WAIT' in text:
                    self.assertGreaterEqual(self.count('refused_invocation'), 1)

    def test_first_scope_wins_and_source_order_effects(self):
        self.write('.PHONY: all first second shared\nall: first second\n'
                   'first: V = first\nsecond: V = second\nfirst second: shared\n'
                   'shared:\n\t@printf "%s" "$(V)" > result\n')
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'first')
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'first')
        self.assertGreaterEqual(self.count('bypasses'), 3)
        text = (self.root / 'Makefile').read_text().replace('all: first second', 'all: second first')
        self.write(text)
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'second')

    def test_target_scope_exports_and_changed_context(self):
        text = ('.PHONY: all first second shared\nall: first second\n'
                'first: export VALUE = first\nsecond: export VALUE = second\n'
                'first second: shared\nshared:\n\t@printf "%s/%s" "$(VALUE)" "$$VALUE" > result\n')
        self.write(text)
        self.generate()
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 3)
        self.assertEqual((self.root / 'result').read_text(), 'first/first')
        self.write(text.replace('VALUE = first', 'VALUE = changed'))
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'changed/changed')
        self.generate('off')
        self.assertEqual((self.root / 'result').read_text(), 'changed/changed')

    def test_generated_include_restart_and_alias_fallback(self):
        (self.root / 'value').write_text('one')
        self.write('-include generated.mk\n.PHONY: all\nall: out\n'
                   'generated.mk: value\n\t@printf "VALUE := %s\\n" "`cat value`" > $@\n'
                   'out: generated.mk\n\t@printf "%s" "$(VALUE)" > $@\n')
        self.generate()
        self.generate()
        self.assertEqual((self.root / 'out').read_text(), 'one')
        (self.root / 'value').write_text('two')
        self.generate()
        self.assertEqual((self.root / 'out').read_text(), 'two')
        (self.root / 'src').mkdir()
        (self.root / 'src' / 'input').write_text('vpath')
        (self.root / 'link').symlink_to('src', target_is_directory=True)
        self.write('VPATH = link\n.PHONY: all\nall: out\nout: input\n\t@cp $< $@\n')
        self.generate()
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 1)
        self.assertEqual((self.root / 'out').read_text(), 'vpath')
        (self.root / 'input').write_text('local')
        self.generate()
        self.assertEqual((self.root / 'out').read_text(), 'local')

    def test_direct_and_recursive_transport_exports(self):
        (self.root / 'Child').write_text('all:\n\t@printf "%s" "$(EXPORTED)" > child\n')
        self.write('export EXPORTED = yes\n.PHONY: all\nall:\n\t@$(MAKE) -f Child\n')
        for mode in ['off', 'reuse']:
            self.command([BINARY, *ALL_FEATURES,
                          f'--internal-resolved-subgraphs={mode}', '-j4'])
            self.assertEqual((self.root / 'child').read_text(), 'yes')
        self.generate()
        self.generate()
        self.assertEqual((self.root / 'child').read_text(), 'yes')

    def test_combined_recipe_and_emission_reuse_after_real_edit(self):
        (self.root / 'input').write_text('source')
        self.write('SELECT := TEXT\nTEXT = $(shell cat $<)\n.PHONY: all\nall: ' +
                   ' '.join(f'o{i}' for i in range(50)) + '\n' +
                   ''.join(f'o{i}: input\n\t@printf "%s" "$($(SELECT))" > $@\n' for i in range(50)))
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        for i in range(4):
            with (self.root / 'Makefile').open('a') as stream:
                stream.write(f'\n.PHONY: witness{i}\nall: witness{i}\nwitness{i}:\n')
            self.generate(extra=extra)
        self.assertGreaterEqual(self.count('bypasses'), 49)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.bypasses', 0), 49)
        self.assertLessEqual(self.counters.get('recipe_preparation.constructor_entries', 0), 1)
        self.assertGreaterEqual(self.counters.get('incremental emission hits', 0), 49)
        self.assertEqual((self.root / 'o49').read_text(), 'source')

    def test_static_prepared_batches_after_recipe_and_global_edits(self):
        self.fixture(50)
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 50)
        self.assertEqual(self.counters.get('recipe_preparation.constructor_entries', 0), 0)
        changed = self.text.replace('"$(VALUE) $+" > $@', '"edit $+" > $@', 1)
        self.write(changed)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 49)
        self.assertLessEqual(self.counters.get('recipe_preparation.constructor_entries', 0), 1)
        self.assertEqual((self.root / 'o0').read_text(), 'edit input')
        self.write(changed.replace('VALUE = old', 'VALUE = new'))
        self.generate(extra=extra)
        self.assertEqual((self.root / 'o49').read_text(), 'new input')
        self.generate(extra=extra)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 50)
        # A newly effectful definition cannot be adopted from the old pure batch.
        self.write(changed.replace('VALUE = old', 'VALUE = $(shell printf effect)'))
        self.generate(extra=extra)
        self.assertEqual((self.root / 'o49').read_text(), 'effect input')

    def test_transitive_static_binding_change_and_interrupted_publication(self):
        import resource
        self.fixture(20)
        self.text = self.text.replace('VALUE = old', 'VALUE = $(INNER)\nINNER = old')
        self.write(self.text)
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 20)
        pointer = self.root / 'build.ninja'
        previous = pointer.resolve()
        previous_bytes = previous.read_bytes()
        self.write(self.text.replace('INNER = old', 'INNER = new'))
        limited = subprocess.run([str(BINARY), '--emit-ninja=.', '--no-cache', *ALL_FEATURES,
                                  '--internal-resolved-subgraphs=reuse', *extra], cwd=self.root,
                                 preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024)),
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        self.assertNotEqual(limited.returncode, 0, limited.stdout)
        self.assertEqual(pointer.resolve(), previous)
        self.assertEqual(previous.read_bytes(), previous_bytes)
        self.generate(extra=extra)
        self.assertEqual((self.root / 'o19').read_text(), 'new input')
        self.assertEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 0)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.counters.get('recipe_preparation.static_bypasses', 0), 20)

    def test_later_parent_export_invalidates_prepared_scope_identity(self):
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        text = ('.PHONY: all first second shared\nall: first second\n'
                'first: V = first\nsecond: V = second\n'
                'second: export NEW = old\nfirst second: shared\n'
                'shared:\n\t@printf "%s" "$(V) $$NEW" > result\n')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'first old')
        self.write(text.replace('NEW = old', 'NEW = new'))
        self.generate(extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'first new')
        self.generate('off', extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'first new')

    def test_late_lexical_alias_scope_cannot_reuse_earlier_prepared_identity(self):
        def sequence(mode):
            with tempfile.TemporaryDirectory(prefix='omktr-alias-scope-') as temporary:
                saved = self.root
                try:
                    self.root = Path(temporary)
                    (self.root / 'dir').mkdir()
                    text = ('.PHONY: all first second\nall: first second\n'
                            'first: export OLD = kept\nfirst: shared\n'
                            'second: V = other\nsecond: dir/../shared\n'
                            'shared:\n\t@printf "%s" "$${OLD-unset}" > result\n')
                    extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
                    self.write(text)
                    self.generate(mode, extra=extra)
                    self.generate(mode, extra=extra)
                    initial = (self.root / 'result').read_text()
                    self.write(text.replace('second: dir/../shared', 'second:'))
                    self.generate(mode, extra=extra)
                    changed = (self.root / 'result').read_text()
                    self.assertEqual(changed, 'kept')
                    return initial, changed
                finally:
                    self.root = saved
        self.assertEqual(sequence('reuse'), sequence('off'))

    def test_lexical_query_cannot_be_replaced_by_previous_provider(self):
        (self.root / 'dir').mkdir()
        (self.root / 'x').write_text('old')
        (self.root / 'x.in').write_text('new')
        text = '.PHONY: all\nall: result\nresult: dir/../x\n\t@cp $< $@\n'
        self.write(text)
        self.generate()
        self.generate()
        self.write(text + 'dir/../%: %.in\n\t@cp $< $@\n')
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'new')
        self.assertGreaterEqual(self.count('lexical_query_replays'), 1)
        self.assertGreaterEqual(self.count('child_interface_changed'), 1)
        self.generate('off')
        self.assertEqual((self.root / 'result').read_text(), 'new')

    def test_symbol_order_with_new_lexical_child_selection(self):
        def sequence(mode):
            with tempfile.TemporaryDirectory(prefix='omktr-symbol-order-') as temporary:
                saved = self.root
                try:
                    self.root = Path(temporary)
                    (self.root / 'dir').mkdir()
                    (self.root / 'symfile').write_text('old')
                    (self.root / 'symfile.in').write_text('new')
                    text = ('.PHONY: all probe\nall: result probe\n'
                            'result: dir/../symfile\n\t@cp $< $@\n'
                            'probe:\n\t@printf "%s" "$(filter sym%,$(.KATI_SYMBOLS))" > symbols\n')
                    self.write(text)
                    self.generate(mode)
                    self.generate(mode)
                    self.write(text + 'dir/../sym%: sym%.in\n\t@cp $< $@\n')
                    self.generate(mode)
                    return ((self.root / 'symbols').read_bytes(), (self.root / 'result').read_text())
                finally:
                    self.root = saved
        self.assertEqual(sequence('reuse'), sequence('off'))

    def test_earlier_missing_implicit_candidate_appears(self):
        (self.root / 'x.alt').write_text('fallback')
        text = ('.PHONY: all\nall: result\nresult: x.o\n\t@cp $< $@\n'
                '%.o: %.c\n\t@cp $< $@\n%.o: %.alt\n\t@cp $< $@\n')
        self.write(text)
        self.generate()
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'fallback')
        (self.root / 'x.c').write_text('preferred')
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'preferred')
        self.assertGreaterEqual(self.count('bypasses'), 1)
        self.generate('off')
        self.assertEqual((self.root / 'result').read_text(), 'preferred')

    def test_reused_plan_preserves_missing_link_source(self):
        (self.root / 'app').write_text('before')
        source = ('.PHONY: all\nall: result\nresult: app\n\t@cp $< $@\n'
                  'LINK.f = cp $< $@; :\n')

        def rebuild():
            stats = self.root / 'stats.jsonl'
            stats.unlink(missing_ok=True)
            self.command([BINARY, '--emit-ninja=.', '-j1',
                          '--internal-resolved-subgraphs=reuse',
                          '--stats-json=stats.jsonl', 'all'])
            self.command(['ninja', '-j4', 'all'])
            return json.loads(stats.read_text().splitlines()[-1])['counters']

        for i in range(3):
            self.write(source + f'.PHONY: unrelated{i}\n')
            counters = rebuild()
            self.assertEqual((self.root / 'result').read_text(), 'before')
        self.assertGreater(counters.get('resolved.bypasses', 0), 0)
        (self.root / 'app.f').write_text('after')
        rebuild()
        self.assertEqual((self.root / 'result').read_text(), 'after')

    def test_reused_vpath_proof_regenerates_for_earlier_provider(self):
        # The shared boundary is resolved live by the first consumer. A
        # separate private input is only observed by the retained second one.
        for mode in ('--internal-resolved-subgraphs=reuse', '--internal-graph-capsules=reuse'):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for path in ('early', 'late'):
                    (root / path).mkdir()
                (root / 'late/shared').write_text('shared')
                (root / 'late/input').write_text('late')
                (root / 'seed').write_text('seed')
                source = ('VPATH = early late\n.PHONY: all\nall: other one.cap two.cap\n'
                          'one.cap: shared\n\t@cp $< $@\n'
                          'two.cap: child shared shared input | shared\n'
                          '\t@printf "%s" "$+ | $|" > $@\nchild: seed\n\t@cp $< $@\n')
                (root / 'Makefile').write_text(source)
                stats = root / 'stats.jsonl'

                def generate():
                    stats.unlink(missing_ok=True)
                    for command in ([BINARY, '--emit-ninja=.', '-j1', mode,
                                     '--stats-json=stats.jsonl', 'all'],
                                    ['ninja', '-j2', 'all']):
                        result = subprocess.run(command, cwd=root, text=True,
                                                stdout=subprocess.PIPE,
                                                stderr=subprocess.STDOUT, timeout=120)
                        self.assertEqual(result.returncode, 0, result.stdout)
                    return json.loads(stats.read_text().splitlines()[-1])['counters']

                (root / 'late/other').touch()
                generate()
                generate()
                # Force a conversion via an unrelated change after settling.
                (root / 'early/other').touch()
                counters = generate()
                counter = ('resolved.direct_adoptions' if mode.startswith('--internal-resolved')
                           else 'capsule.accepted_packets')
                self.assertGreater(counters.get(counter, 0), 0)
                self.assertIn('late/shared late/shared late/input', (root / 'two.cap').read_text())
                self.assertEqual(generate().get('converter.completed_ninja_generations', 0), 0)
                (root / 'early/input').write_text('early')
                os.utime(root / 'early/input', (1, 1))
                self.assertGreater(generate().get('regen.vpath_proof_refusals', 0), 0)
                self.assertIn('late/shared late/shared early/input', (root / 'two.cap').read_text())

    def test_vpath_provider_retarget_after_parent_reuse(self):
        for name in ['one', 'two']:
            (self.root / name).mkdir()
            (self.root / name / 'input').write_text(name)
        (self.root / 'provider').symlink_to('one', target_is_directory=True)
        self.write('VPATH = provider\n.PHONY: all\nall: result\nresult: input\n\t@cp $< $@\n')
        self.generate()
        self.generate()
        (self.root / 'provider').unlink()
        (self.root / 'provider').symlink_to('two', target_is_directory=True)
        newer = (self.root / 'result').stat().st_mtime_ns + 1000000000
        os.utime(self.root / 'two' / 'input', ns=(newer, newer))
        self.generate()
        self.assertEqual((self.root / 'result').read_text(), 'two')
        self.generate('off')
        self.assertEqual((self.root / 'result').read_text(), 'two')

    def test_vpath_prequery_rewrite_invalidates_with_new_implicit_rule(self):
        (self.root / 'sources').mkdir()
        (self.root / 'sources' / 'item.c').write_text('old source')
        (self.root / 'item.seed').write_text('generated')
        text = ('VPATH = sources\n.PHONY: all\nall: result\n'
                'result: item.c\n\t@cp $< $@\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.count('bypasses'), 2)
        self.write(text + '%.c: %.seed\n\t@cp $< $@\n')
        self.generate(extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'generated')
        self.generate('off', extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'generated')

    def test_vpath_with_implicit_candidates_and_a_new_missing_source(self):
        (self.root / 'sources').mkdir()
        (self.root / 'sources' / 'item.c').write_text('vpath')
        text = ('VPATH = sources\n.PHONY: all\nall: result\n'
                'result: item.c\n\t@cp $< $@\n'
                '%.c: %.seed\n\t@cp $< $@\n')
        extra = ('--internal-recipe-preparation=reuse', '--internal-incremental-emission=reuse')
        self.write(text)
        self.generate(extra=extra)
        self.generate(extra=extra)
        self.assertGreaterEqual(self.count('bypasses'), 2)
        self.assertEqual((self.root / 'result').read_text(), 'vpath')
        (self.root / 'item.seed').write_text('new source')
        self.generate(extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'new source')
        self.generate('off', extra=extra)
        self.assertEqual((self.root / 'result').read_text(), 'new source')

    def test_include_resolution_cannot_replace_main_reachable_index(self):
        self.fixture(20)
        (self.root / 'config.mk').write_text('CONFIG := current\n')
        self.write('include config.mk\n' + self.text)
        self.generate()
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 20)
        self.assertGreaterEqual(self.counters.get('resolved.builders.include_role', 0), 1)

    def test_pattern_context_and_rejected_selection_reuse(self):
        (self.root / 'x.c').write_text('source')
        text = ('FLAG = base\n%.o: FLAG += pattern\n'
                '.PHONY: all\nall: x.o independent\n'
                '%.o: %.c\n\t@printf "%s" "$(FLAG) $< $@" > $@\n'
                'independent:\n\t@printf old > $@\n')
        self.write(text)
        self.generate()
        self.generate()
        self.assertEqual((self.root / 'x.o').read_text(), 'base pattern x.c x.o')
        self.assertGreaterEqual(self.count('bypasses'), 3)
        self.write(text.replace('printf old', 'printf new'))
        self.generate()
        self.assertGreaterEqual(self.count('bypasses'), 2)
        self.write(text.replace('FLAG = base', 'FLAG = changed'))
        self.generate()
        self.assertEqual((self.root / 'x.o').read_text(), 'changed pattern x.c x.o')
        self.generate('off')
        self.assertEqual((self.root / 'x.o').read_text(), 'changed pattern x.c x.o')

    def test_opt_in_and_feature_ablation(self):
        self.fixture()
        for extra in [('--internal-graph-optimizations=off',),
                      ('--internal-disable-graph-optimization=resolved_subgraphs',)]:
            self.generate('reuse', extra)
            self.assertEqual(self.count('calls'), 0)
        result = self.command([BINARY, '--internal-resolved-subgraphs=unknown'], check=False)
        self.assertNotEqual(result.returncode, 0)

if __name__ == '__main__':
    unittest.main()

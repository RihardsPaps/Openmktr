#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""The trace describes real builds and is never an input to freshness."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


BINARY = Path(os.environ.get("OMKTR_BINARY", Path(__file__).resolve().parents[1] / "omktr")).resolve()

# A rendezvous makes the overlap assertion independent of worker startup time.
DIAMOND = """\
end: left right
	@touch $@
left: start
	@touch left.ready; while ! test -f right.ready; do sleep 0.01; done; sleep 0.015; touch $@
right: start
	@touch right.ready; while ! test -f left.ready; do sleep 0.01; done; sleep 0.015; touch $@
start:
	@printf '%s' hidden-command-text > $@
"""


class Timeline(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.path = self.root / 'trace file.json'
        self.makefile = self.root / "Makefile"
        self.makefile.write_text(DIAMOND)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MAKE", "KATI_", "OMKTR_"))}

    def invoke(self, *options, success=True):
        p = subprocess.run([BINARY, *options], cwd=self.root, env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(success, p.returncode == 0, (options, p.stdout, p.stderr))
        return p

    def load(self):
        raw = self.path.read_text()
        self.assertNotIn('hidden-command-text', raw)
        report = json.loads(raw)
        self.assertEqual(report['openmktrTimeline'], 1)
        self.assertTrue(any(e['cat'] == 'phase' for e in report['traceEvents']))
        for e in report['traceEvents']:
            self.assertGreaterEqual(e['ts'], 0)
            self.assertIn(e['ph'], ('i', 'X'))
            if e['ph'] == 'X':
                self.assertGreater(e['dur'], 0)
        self.report = report
        self.events = report['traceEvents']

    def rows(self, category):
        return [e for e in self.events if e['cat'] == category]

    def diamond(self, category):
        rows = {e['name']: e for e in self.rows(category)}
        self.assertEqual(set(rows), {'start', 'left', 'right', 'end'})
        left, right = rows['left'], rows['right']
        self.assertLess(max(left['ts'], right['ts']),
                        min(e['ts'] + e['dur'] for e in (left, right)))
        self.assertNotEqual(left['tid'], right['tid'])
        return rows

    def test_direct(self):
        self.invoke('-j4', '--timeline', self.path)
        self.load()
        rows = self.diamond('recipe')
        self.assertTrue(self.rows('queue'))
        self.assertTrue(self.rows('resource'))
        self.assertCountEqual(rows['start']['args']['parentIds'],
                              [rows[k]['args']['targetId'] for k in ('left', 'right')])
        critical = self.report['criticalPath']
        branch = max(('left', 'right'), key=lambda k: rows[k]['dur'])
        self.assertEqual(critical['targets'], ['start', branch, 'end'])
        self.assertEqual(critical['duration_us'],
                         sum(e['dur'] for e in rows.values() if e['args']['critical']))
        self.invoke('-j4', f'--timeline={self.path}')
        self.load()
        self.assertIsNone(self.report['criticalPath'])
        self.assertFalse(self.rows('recipe'))
        self.assertTrue(any(e['args']['decision'] == 'current' for e in self.rows('target')))

    def test_managed(self):
        options = ('--ninja', '-j4', f'--timeline={self.path}')
        self.invoke(*options)
        self.load()
        rows = self.diamond('ninja')
        self.assertEqual(self.rows('graph')[0]['name'], 'published')
        self.assertTrue(self.report['staticGraph'])
        path = self.report['criticalPath']
        self.assertEqual(path['targets'][0], 'start')
        self.assertEqual(path['targets'][-1], 'end')
        self.assertEqual(path['duration_us'], rows['start']['dur'] + rows['end']['dur'] +
                         max(rows[k]['dur'] for k in ('left', 'right')))
        self.invoke(*options)
        self.load()
        self.assertFalse(self.rows('ninja'))
        self.assertEqual(self.rows('graph')[0]['name'], 'reused')
        self.assertIn("No need to regenerate", self.invoke('--ninja', '-j4').stderr)
        (self.root / 'end').unlink()
        self.invoke(*options)
        self.load()
        self.assertEqual([e['name'] for e in self.rows('ninja')], ['end'])

    def test_managed_grouped_outputs_count_once(self):
        self.makefile.write_text(
            "target: out\\ file other\n\t@sleep 0.01; touch $@\n"
            "out\\ file other &: input\n\t@sleep 0.01; touch 'out file' other\n"
            "input:\n\t@sleep 0.01; touch input\n")
        self.invoke("--ninja", "-j4", f"--timeline={self.path}", "target")
        self.load()
        rows = {e['name']: e for e in self.rows('ninja')}
        self.assertEqual(rows['out file']['args'], rows['other']['args'])
        self.assertEqual(rows['other']['args']['parentIds'], [rows['target']['args']['targetId']])
        path = self.report['criticalPath']
        self.assertEqual(path['targets'], ['input', 'out file', 'target'])
        self.assertEqual(path['duration_us'], sum(rows[k]['dur'] for k in path['targets']))

    def test_generator(self):
        self.invoke('--emit-ninja=.', f'--timeline={self.path}')
        self.load()
        self.assertEqual(self.report['mode'], 'generator')
        self.assertFalse(self.rows('ninja'))
        self.assertFalse((self.root / 'end').exists())

    def test_failure_serial_and_quoting(self):
        self.makefile.write_text('all: | has"quote\n\t@exit 7\nhas"quote:\n\t@touch ok\n')
        self.invoke('-j1', f'--timeline={self.path}', success=False)
        self.load()
        self.assertEqual(self.report['criticalPath']['targets'], ['has"quote', 'all'])
        self.assertEqual(self.rows('recipe')[-1]['args']['status'], 7)

    def test_refuse_existing_output(self):
        self.invoke('--timeline=Makefile', success=False)
        self.assertEqual(self.makefile.read_text(), DIAMOND)
        self.assertFalse((self.root / 'start').exists())
        self.path.symlink_to(self.makefile)
        self.invoke('--ninja', f'--timeline={self.path}', success=False)
        self.assertTrue(self.path.is_symlink())


if __name__ == '__main__':
    unittest.main()

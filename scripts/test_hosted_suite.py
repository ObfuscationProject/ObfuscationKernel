#!/usr/bin/env python3
"""Check the actual CI matrix and exercise the driver with tiny local runners."""
import ast
from collections import Counter
from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

import hosted_suite as suite
from hosted_schedule import PROFILE_GROUPS, check_coverage, schedule, timings


class Scheduling(unittest.TestCase):
    def test_matrix(self):
        workflow = (suite.ROOT / '.github/workflows/kernel.yml').read_text()
        job = workflow.split('\n  hosted-suite:', 1)[1].split('\n  build-and-test:', 1)[0]
        matrix = json.loads(re.search(r'shard: (\[.*\])', job)[1])
        count = int(re.search(r'--shard \$\{\{ matrix.shard \}\}/(\d+)', job)[1])
        self.assertEqual(sorted(matrix), list(range(1, count + 1)))
        self.assertIn('--ext4-fixture', job)
        self.assertRegex(job, r'--cache-mib [1-9]\d*')
        self.assertIn('actions/cache/restore@', job)
        saves = [step for step in job.split('      - ') if 'actions/cache/save@' in step]
        self.assertEqual(len(saves), 1)
        self.assertIn("if: github.event_name == 'push' && github.ref == 'refs/heads/main' &&", saves[0])
        self.assertNotIn('uses: actions/cache@', job)
        names = {n for n in suite.runners() if suite.classify(n) in ('self', 'fixture')}
        shards = schedule(names, suite.TRIPLES, count, timings())
        self.assertEqual(shards, schedule(sorted(names, reverse=True), suite.TRIPLES, count, timings()))
        loads = [sum(task.weight for task in shard) for shard in shards]
        self.assertLess(max(loads), 1.1 * sum(loads) / count)
        split = {name for group in PROFILE_GROUPS for name in group}
        self.assertFalse(split - names)
        for name in names:
            assigned = [task.arch for index in matrix for task in shards[index - 1] if task.name == name]
            if name not in split:
                self.assertEqual(assigned, [None], name)
                continue
            script = (suite.SCRIPTS / f'test_{name}.py').read_text()
            profiles = re.search(r'^ARCH(?:ES|ITECTURES)\s*=\s*(\([^)]+\))', script, re.M)
            self.assertCountEqual(assigned, ast.literal_eval(profiles[1]), name)
            self.assertRegex(script, r"""--arch.*default\s*=\s*['"]all['"]""")
            for arch in assigned:
                argv = suite.argv(name, 'self', Path('out'), None, None, True, arch)
                self.assertEqual(argv[argv.index('--arch') + 1], arch)
                self.assertEqual('--sanitize' in argv, '--sanitize' in suite.options(name)[0])

    def test_new_runner_and_missing_or_repeated_rows(self):
        names = {'new_runner', 'native_futex_bucket', 'native_futex_operations', 'smp_locks'}
        for count in (1, 2, 10, 11, 17):
            shards = schedule(names, suite.TRIPLES, count, timings())
            counts = Counter(job.name for shard in shards for job in shard)
            self.assertEqual(counts['new_runner'], 1)
            self.assertEqual(counts['native_futex_bucket'], 10 if count >= 10 else 1)
            if count >= 10:
                for shard in shards:
                    self.assertLessEqual(len({j.arch for j in shard if j.arch}), 1)
            removed = next(shard for shard in shards if shard).pop()
            with self.assertRaises(ValueError):
                check_coverage(shards, names, suite.TRIPLES)
            shards[0].extend([removed, removed])
            with self.assertRaises(ValueError):
                check_coverage(shards, names, suite.TRIPLES)
        with self.assertRaises(ValueError):
            schedule(names, suite.TRIPLES, 0, {})

    def test_limits(self):
        jobs = schedule({'native_futex_bucket', 'smp_locks'}, suite.TRIPLES, 1, timings())[0]
        heavy, light = jobs
        self.assertGreater(heavy.limit(False), 3600)
        self.assertGreater(heavy.limit(True), heavy.limit(False))
        self.assertLess(light.limit(False), heavy.limit(False))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'times.json'
            for seconds in (0, -1, 'bad', True, 1.5):
                path.write_text(json.dumps({'measured': {'a': seconds}, 'estimated': {}}))
                with self.assertRaises(ValueError):
                    timings(path)
            path.write_text(json.dumps({'measured': {'a': 1}, 'estimated': {'2': ['a']}}))
            with self.assertRaises(ValueError):
                timings(path)


class Driver(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name)
        root = self.work / 'kernel'
        scripts = root / 'scripts'
        scripts.mkdir(parents=True)
        self.enterContext(patch.multiple(suite, ROOT=root, SCRIPTS=scripts,
                                         TOOLCHAIN={}, INPUTS={}, FIXTURE={}, QUARANTINE={}))
        (scripts / 'test_model.py').write_text("import os\nprint(os.environ['OK_HOSTED_OBJECTS'])\n")
        (scripts / 'test_failure.py').write_text('raise SystemExit(7)\n')
        (scripts / 'test_stall.py').write_text('import time\ntime.sleep(60)\n')

    def invoke(self, output, *args):
        with patch.object(sys, 'argv', ['suite', '--jobs', '1', '--output', str(output), *args]), redirect_stdout(io.StringIO()):
            return suite.main()

    def test_options_and_failures(self):
        store = self.work / 'cache'
        with patch.dict(os.environ, OK_HOSTED_OBJECTS=str(store)):
            self.assertEqual(self.invoke(self.work / 'off', '--no-cache', '--only', 'model'), 0)
            self.assertEqual((self.work / 'off/model.log').read_text(), '\n')
        output = self.work / 'enabled'
        self.assertEqual(self.invoke(output, '--object-store', str(store), '--timeout', '2'), 1)
        self.assertEqual((output / 'model.log').read_text().strip(), str(store))
        results = json.loads((output / 'summary.json').read_text())['results']
        self.assertEqual(results['model']['status'], 'pass')
        self.assertEqual(results['failure']['status'], 'fail(7)')
        self.assertEqual(results['stall']['status'], 'timeout')
        self.assertEqual(results['stall']['timeout'], 2)

    def test_bad_arguments(self):
        for args in (['--shard', '0/11'], ['--shard', '2/1'], ['--shard', '1/x'], ['--timeout', '0'],
                     ['--only', 'absent'], ['--no-cache', '--object-store', str(self.work)],
                     ['--object-store', str(suite.ROOT)], ['--cache-mib', '0'], ['--cache-mib', '1', '--no-cache']):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.invoke(self.work / 'bad', *args)


if __name__ == '__main__':
    unittest.main()

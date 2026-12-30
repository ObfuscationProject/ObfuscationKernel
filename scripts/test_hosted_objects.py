#!/usr/bin/env python3
"""Exercise object reuse and invalidation with small real hosted compilations."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from hosted_objects import build, cached_cxx, trim


class Objects(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.store = self.root / 'objects'
        self.enterContext(patch.dict(os.environ, OK_HOSTED_OBJECTS=str(self.store)))
        self.cxx = Path(shutil.which('g++')).resolve()
        self.source = self.root / 'src'
        self.source.mkdir()
        self.unit = self.source / 'value.cpp'
        self.unit.write_text('#include "api.hpp"\nint value() { return NUMBER + OFFSET; }\n')
        (self.source / 'api.hpp').write_text('#include "nested.hpp"\n')
        self.header = self.source / 'nested.hpp'
        self.header.write_text('#define NUMBER 1\n')
        self.main = self.source / 'main.cpp'
        self.main.write_text('int value(); int main() { return value(); }\n')
        self.record = {'source_sha256': {}, 'tool_sha256': {}}
        self.driver = cached_cxx(self.root, self.cxx, self.record)

    def compile(self, name, offset=2):
        return subprocess.run([self.driver, '-std=c++23', '-c', f'-DOFFSET={offset}', '-Werror',
                               '-o', name + '.o', 'src/value.cpp', '-MMD', '-MF', name + '.d'],
                              cwd=self.root, capture_output=True, check=True).stderr

    def test_parallel(self):
        with ThreadPoolExecutor(2) as pool:
            logs = list(pool.map(self.compile, ('a', 'b')))
        self.assertEqual(sum(b'hosted object hit' in log for log in logs), 1)
        self.assertEqual((self.root / 'a.o').read_bytes(), (self.root / 'b.o').read_bytes())
        for name in ('a', 'b'):
            deps = (self.root / (name + '.d')).read_text()
            self.assertIn(name + '.o:', deps)
            self.assertIn('src/nested.hpp', deps)
        for path, digest in {**self.record['source_sha256'], **self.record['tool_sha256']}.items():
            self.assertEqual(hashlib.sha256((self.root / path).read_bytes()).hexdigest(), digest)
        self.assertIn(str(self.cxx), self.record['tool_sha256'])

    def test_inputs_and_damage(self):
        hit = b'hosted object hit'
        self.assertNotIn(hit, self.compile('first'))
        self.assertIn(hit, self.compile('repeat'))
        entry, = self.store.glob('*.obj')
        entry.write_bytes(b'truncated')
        self.assertNotIn(hit, self.compile('repaired'))
        self.assertNotIn(hit, self.compile('flags', 4))
        self.header.write_text('#define NUMBER 3\n')
        self.assertNotIn(hit, self.compile('nested'))
        self.unit.write_text('int value() { return 7; }\n')
        self.assertNotIn(hit, self.compile('source'))
        self.unit.write_text('int value() { return missing; }\n')
        with self.assertRaises(subprocess.CalledProcessError):
            self.compile('broken')
        self.assertEqual(len(list(self.store.glob('*.obj'))), 4)
        self.unit.write_text('#include "absent.hpp"\n')
        with self.assertRaises(subprocess.CalledProcessError):
            self.compile('missing')

    def test_trim_and_wrong_key(self):
        self.compile('old')
        old, = self.store.glob('*.obj')
        self.compile('new', 4)
        new, = set(self.store.glob('*.obj')) - {old}
        shutil.copyfile(old, new)
        self.assertNotIn(b'hosted object hit', self.compile('new', 4))
        os.utime(old, (1, 1))
        other = self.store / 'unrelated.obj'
        other.write_bytes(b'keep')
        trim(self.store, new.stat().st_size)
        self.assertFalse(old.exists())
        self.assertIn(b'hosted object hit', self.compile('restored', 4))
        trim(self.store, 1)
        self.assertEqual(list(self.store.glob('*.obj')), [other])

    def test_changed_driver(self):
        driver = self.root / 'driver'
        driver.write_text(f'#!/bin/sh\nexec "{self.cxx}" "$@"\n')
        driver.chmod(0o755)
        self.driver = cached_cxx(self.root, driver, self.record)
        self.compile('original')
        driver.write_text(driver.read_text() + '# changed\n')
        with self.assertRaises(subprocess.CalledProcessError):
            self.compile('changed')
        self.driver = cached_cxx(self.root, driver, self.record)
        self.assertNotIn(b'hosted object hit', self.compile('new'))

    def test_xmake_snapshots(self):
        env = dict(os.environ, XMAKE_ROOT='y', XMAKE_GLOBALDIR=str(self.root / 'global'))
        for index, value in enumerate((1, 1, 2)):
            source = self.root / str(index)
            shutil.copytree(self.source, source / 'src')
            (source / 'src/nested.hpp').write_text(f'#define NUMBER {value}\n')
            driver = cached_cxx(source, self.cxx, self.record)
            (source / 'xmake.lua').write_text(f"""
set_languages("c++23")
toolchain("model")
    set_kind("standalone")
    set_toolset("cxx", "{driver}")
    set_toolset("ld", "{driver}")
toolchain_end()
target("sample")
    set_kind("binary")
    set_targetdir("bin")
    set_toolchains("model")
    add_defines("OFFSET=2")
    add_files("src/value.cpp", "src/main.cpp")
""")
            for args in (['f', '-c', '-y', '--ccache=n'], ['build', '-j1', '-v', 'sample']):
                subprocess.run(['xmake', args[0], '-P', str(source), *args[1:]], env=env, cwd=source, check=True)
            self.assertEqual(subprocess.run([source / 'bin/sample']).returncode, value + 2)
            self.assertEqual(len(list(self.store.glob('*.obj'))), value + 1)

    def test_link_and_disable(self):
        binary = self.root / 'test'
        command = [self.cxx, '-std=c++23', '-DOFFSET=3', self.unit, self.main, '-o', binary]
        build(command)
        self.assertEqual(subprocess.run([binary]).returncode, 4)
        self.header.write_text('#define NUMBER 5\n')
        build(command)
        self.assertEqual(subprocess.run([binary]).returncode, 8)
        del os.environ['OK_HOSTED_OBJECTS']
        self.assertEqual(cached_cxx(self.root, self.cxx, self.record), self.cxx)
        self.header.write_text('#define NUMBER 7\n')
        build(command)
        self.assertEqual(subprocess.run([binary]).returncode, 10)
        self.assertEqual(len(list(self.store.glob('*.obj'))), 3)


if __name__ == '__main__':
    unittest.main()

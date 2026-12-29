#!/usr/bin/env python3
"""Hosted model of the shared-memory files (memfd) under all ten profiles.

Sizes, growth by ftruncate and by writes past the end, seals, aliases, the
retirement ledger and injected refusals; with the real spin lock, host threads
standing in for CPUs grow and seal one file together. Model coverage only: no
guest and no hardware execution.
"""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ARCHITECTURES = ('i386', 'x86_64', 'aarch64', 'arm32', 'rv64', 'rv32', 'loongarch64', 'mips', 'mips64', 'ppc')
SOURCES = ('tests/host/native_shared_files_tests.cpp', 'src/arch/arch.cpp', 'src/arch/terminal_power.cpp',
           'src/memory/memory.cpp')
MARKER = 'PASS shared file owner ledger: '


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--arch', choices=('all', *ARCHITECTURES), default='all')
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1')
    with tempfile.TemporaryDirectory(prefix='ok-shared-files-') as directory:
        for arch in ARCHITECTURES if args.arch == 'all' else (args.arch,):
            # The spin lock everywhere, and the one-CPU lock once.
            for model in ('spin', 'up') if arch in ('x86_64', args.arch) else ('spin',):
                binary = Path(directory) / f'{arch}-{model}'
                subprocess.run([args.cxx, '-std=c++23', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                                '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Iinclude',
                                '-DOK_ARCH_TARGET_' + arch.upper(), '-DOK_ENABLE_TEST_POINTS=1',
                                *(['-DOK_HOSTED_LOCK_MODEL=1'] if model == 'spin' else []),
                                *SOURCES, f'src/arch/{arch}/ops.cpp', '-o', str(binary)], cwd=root, check=True)
                output = subprocess.run([str(binary)], env=environment, check=True, timeout=300, text=True,
                                        stdout=subprocess.PIPE).stdout
                prefix, marker, result = output.partition(MARKER)
                if not marker or (prefix and not prefix.endswith("\n")):
                    raise SystemExit(f'{arch} {model}: missing success marker')
                print(f'{prefix}PASS {arch} lock={model} {result.strip()}', flush=True)


if __name__ == '__main__':
    main()

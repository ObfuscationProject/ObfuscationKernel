#!/usr/bin/env python3
"""Measure hosted kernel paths with real locks. No guest or hardware execution."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = (
    'tests/host/smp_scaling.cpp',
    'src/sched/scheduler.cpp', 'src/sched/descriptions.cpp', 'src/sched/process.cpp',
    'src/arch/arch.cpp', 'src/arch/x86_64/ops.cpp', 'src/arch/terminal_power.cpp',
    'src/memory/memory.cpp', 'src/driver/driver.cpp', 'src/fs/vfs.cpp', 'src/net/native_udp.cpp',
    'src/posix/fd.cpp', 'src/posix/path.cpp', 'src/posix/posix.cpp',
    'src/core/module_tasks.cpp', 'src/smp/smp.cpp',
)
THREADS = (1, 2, 4, 8)


def check_module_gate(cxx):
    # Modules import the kernel's actual gate, without OK_ARCH_SMP_START.
    source = """
#include "ok/fs/vfs.hpp"
using Gate = decltype(ok::fs::name_gate);
static_assert(alignof(Gate) == 64);
static_assert(sizeof(Gate) == 64 * (1 + ok::smp::max_cpus));
"""
    for mode in ('OK_NATIVE_MODULE_BUILD', 'OK_ARCH_SMP_START'):
        subprocess.run([
            *shlex.split(cxx), '-std=c++23', '-fsyntax-only', '-Iinclude',
            '-DOK_ARCH_TARGET_X86_64', '-D' + mode, '-x', 'c++', '-',
        ], cwd=ROOT, check=True, input=source, text=True)


def table(output):
    rows = {}
    for line in output.splitlines():
        name, threads, completed, rate, *waits = line.split()
        n = int(threads)
        count, remainder = divmod(int(completed), n)
        expected, row = rows.setdefault(name, (count, {}))
        if remainder or count != expected or n in row or not count:
            raise ValueError(f'inconsistent work for {name} with {n} workers')
        cell = f'{int(rate):,}'
        if waits:
            cell += ' · ' + ' '.join(waits)
        row[n] = cell
    if len(rows) != 19:
        raise ValueError('incomplete scaling run')
    lines = ['| Operation | Per worker | 1 | 2 | 4 | 8 |', '| --- | ---: | ---: | ---: | ---: | ---: |']
    for name, (count, row) in rows.items():
        if set(row) != set(THREADS):
            raise ValueError(f'incomplete thread counts for {name}')
        cells = ' | '.join(row[n] for n in THREADS)
        lines.append(f'| {name} | {count} | {cells} |')
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    check_module_gate(args.cxx)
    with tempfile.TemporaryDirectory(prefix='ok-smp-scaling-') as tmp:
        binary = Path(tmp) / 'scaling'
        subprocess.run([
            *shlex.split(args.cxx), '-std=c++23', '-O2', '-pthread', '-fno-exceptions',
            '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-ffunction-sections', '-fdata-sections',
            '-Iinclude', '-Isrc', '-DOK_ARCH_TARGET_X86_64', '-DOK_HOSTED_LOCK_MODEL',
            '-DOK_LOCK_DEBUG', '-DOK_HOSTED_LOCK_TIMING', '-DOK_HOSTED_IMAGE_CACHE',
            '-Wl,--gc-sections', *SOURCES, '-o', binary,
        ], cwd=ROOT, check=True)
        output = subprocess.check_output([binary], cwd=ROOT, text=True)
    print('Hosted model, ops/s · lock rank=wait ns/op. Unlisted ranks measured zero wait.\n')
    print(table(output))


if __name__ == '__main__':
    main()

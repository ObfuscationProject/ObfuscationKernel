#!/usr/bin/env python3
"""Measure hosted kernel paths with real locks. No guest or hardware execution."""
import argparse
import os
from pathlib import Path
from statistics import median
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


def samples(output):
    rows = {}
    for line in output.splitlines():
        name, threads, completed, rate, writes, *locks = line.split()
        n, done = int(threads), int(completed)
        key = name, n
        if n not in THREADS or key in rows or done <= 0 or done % n:
            raise ValueError(f'inconsistent work for {name} with {n} workers')
        by_rank = {}
        for lock in locks:
            rank, counts = lock.split('=')
            by_rank[int(rank)] = tuple(int(x) / done for x in counts.split('/'))
        rows[key] = done // n, int(rate), int(writes) / done, by_rank
    if len(rows) != 19 * len(THREADS):
        raise ValueError('incomplete scaling run')
    return rows


def table(outputs):
    runs = [samples(output) for output in outputs]
    rows = {}
    for key in runs[0]:
        name, n = key
        work, rates, writes, locks = zip(*(run[key] for run in runs))
        expected, row = rows.setdefault(name, (work[0], {}))
        if set(work) != {expected}:
            raise ValueError(f'inconsistent work for {name}')
        counts = [tuple(sum(values[i] for values in run.values()) for run in locks) for i in (0, 1)]
        cell = f'{median(rates):,} · {median(counts[0]):.2f}/{median(counts[1]):.3f}/{median(writes):.2f}'
        for rank in sorted(set().union(*locks)):
            ns = median(run.get(rank, (0, 0, 0))[2] for run in locks)
            if ns:
                cell += f' {rank}={ns:.1f}'
        row[n] = cell
    lines = ['| Operation | Per worker | 1 | 2 | 4 | 8 |', '| --- | ---: | ---: | ---: | ---: | ---: |']
    for name, (count, row) in rows.items():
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
        outputs = [subprocess.check_output([binary], cwd=ROOT, text=True) for _ in range(5)]
    print('Pinned hosted medians of five runs. Ops/s · acquisitions/waits/shared writes per op, rank=wait ns/op.\n')
    print(table(outputs))


if __name__ == '__main__':
    main()

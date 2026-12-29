#!/usr/bin/env python3
"""Boot and secondary CPU returns with a synthetic x86_64 trap backend. No guest execution."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--smp', action='store_true', help='use the hosted task and queue spin locks')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    sources = [root / 'tests/host/loop_cost_tests.cpp']
    for part in ('core', 'rescue', 'driver', 'fs', 'gui', 'interrupt', 'ipc', 'memory',
                 'net', 'posix', 'sched', 'smp', 'syscall', 'user'):
        sources.extend(path for path in sorted((root / 'src' / part).rglob('*.cpp'))
                       if path.name not in ('entry.cpp', 'kernel_main.cpp', 'runtime.cpp')
                       and path.parent.name != 'runtime')
    sources.extend(root / path for path in ('src/arch/arch.cpp', 'src/arch/terminal_power.cpp',
                                            'src/arch/x86_64/ops.cpp'))
    with tempfile.TemporaryDirectory(prefix='ok-loop-cost-') as scratch:
        binary = Path(scratch) / 'loop-cost'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1', '-Wall', '-Wextra',
                        '-Wpedantic', '-Werror', '-pthread', '-ffunction-sections', '-fdata-sections',
                        '-Wl,--gc-sections', '-DOK_ARCH_TARGET_X86_64', '-DOK_LOCK_DEBUG',
                        *(['-DOK_HOSTED_LOCK_MODEL'] if args.smp else []),
                        '-I', root / 'include', '-include', root / 'tests/host/net_cost.hpp', *sources, '-o', binary], check=True)
        if args.smp:
            subprocess.run([binary, 'signals'], check=True)
        else:
            subprocess.run([binary, 'single'], check=True)
            subprocess.run([binary], check=True)
            for step in ('local-timer-uncalibrated', 'execution-backend', 'boot-clock'):
                subprocess.run([binary, 'bringup', step], check=True)


if __name__ == '__main__':
    main()

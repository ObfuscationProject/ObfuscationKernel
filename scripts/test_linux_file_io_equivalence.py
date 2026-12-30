#!/usr/bin/env python3
"""Model test: the free path of the Linux file-I/O calls (route_linux, free_file_call) equals the
kernel-lock path (both share ok/user/linux_file_io.hpp), and a provider without its own gate stays
under the lock, on all ten Linux profiles with a hosted mapping/copy backend.

On x86_64 Linux also compare generated call sequences against the local host.
Use --differential-only to run just those comparisons and --sequences 512 for a longer run.
Built with OK_LOCK_DEBUG. Model coverage only: no guest executes.
"""
import argparse
import os
from pathlib import Path
import platform
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--sequences', type=int, default=32, help='generated sequences per Linux comparison group')
    parser.add_argument('--differential-only', action='store_true', help='only compare Linux with the x86_64 model')
    args = parser.parse_args()
    differential = platform.system() == 'Linux' and platform.machine() == 'x86_64'
    if args.differential_only and not differential:
        parser.error('differential tests require an x86_64 Linux host')
    if not 1 <= args.sequences <= 1000000:
        parser.error('--sequences must be between 1 and 1000000')
    root = Path(__file__).resolve().parents[1]
    sources = [root/'tests/host/linux_file_io_equivalence_tests.cpp']
    if differential:
        sources.extend(sorted((root/'tests/host').glob('linux_differential*.cpp')))
    for directory in ('core', 'rescue', 'driver', 'fs', 'gui', 'interrupt', 'ipc', 'memory',
                      'net', 'posix', 'sched', 'smp', 'syscall', 'user'):
        sources.extend(path for path in sorted((root/'src'/directory).rglob('*.cpp'))
                       if path.name not in ('entry.cpp', 'kernel_main.cpp', 'runtime.cpp') and path.parent.name != 'runtime')
    sources.extend(root/path for path in ('src/arch/arch.cpp', 'src/arch/terminal_power.cpp', 'src/arch/x86_64/ops.cpp'))
    with tempfile.TemporaryDirectory(prefix='ok-linux-file-io-') as directory:
        executable = Path(directory)/'file-io-equivalence-tests'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1', '-g', '-Wall', '-Wextra',
                        '-Wpedantic', '-Werror', '-pthread', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []),
                        *(['-DOK_LINUX_DIFFERENTIAL'] if differential else []),
                        '-DOK_ARCH_TARGET_X86_64', '-DOK_LOCK_DEBUG', '-I', str(root/'include'),
                        *(str(path) for path in sources), '-o', str(executable)], check=True)
        if differential:
            subprocess.run([str(executable), str(args.sequences)], cwd=directory, check=True)
        if args.differential_only:
            return
        subprocess.run([str(executable)], check=True)
    print('PASS all ten Linux file I/O equivalence profiles: free path equals the kernel-lock path; no guest execution', flush=True)


if __name__ == '__main__':
    main()

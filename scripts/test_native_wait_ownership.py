#!/usr/bin/env python3
"""Exercise actual runtime wait continuations with hosted backends; no user execution."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from hosted_models import NATIVE_DISPATCH
from hosted_objects import build


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--storage', action='store_true', help='exercise charged process and lease storage')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    test = 'native_task_storage_tests.cpp' if args.storage else 'native_wait_ownership_tests.cpp'
    sources = [root/'tests/host'/test]
    if not args.sanitize and not args.storage:
        sources.extend(root / path for path in NATIVE_DISPATCH)
    else:
        for directory in ('core', 'rescue', 'driver', 'fs', 'gui', 'interrupt', 'ipc', 'memory',
                          'net', 'posix', 'sched', 'smp', 'syscall', 'user'):
            sources.extend(path for path in sorted((root/'src'/directory).rglob('*.cpp'))
                           if path.name not in ('entry.cpp', 'kernel_main.cpp', 'runtime.cpp') and path.parent.name != 'runtime')
        sources.extend(root/path for path in ('src/arch/arch.cpp', 'src/arch/terminal_power.cpp'))
    sources.append(root / 'src/arch/x86_64/ops.cpp')
    with tempfile.TemporaryDirectory(prefix='ok-native-wait-owner-') as directory:
        executable = Path(directory)/'wait-tests'
        build([*shlex.split(args.cxx), '-std=c++23', '-O1' if args.sanitize else '-O2', '-g', '-Wall', '-Wextra',
               '-Wpedantic', '-Werror', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
               *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []),
               *(['-DOK_HOSTED_OWNER_ROWS', '-DOK_NATIVE_SIGNAL_RUNTIME'] if args.storage else []),
               '-DOK_ARCH_TARGET_X86_64', '-I', str(root/'include'),
               *(str(path) for path in sources), '-o', str(executable)])
        subprocess.run([str(executable)], check=True)
    print('PASS native wait ownership: hosted runtime continuation; no guest execution', flush=True)


if __name__ == '__main__':
    main()

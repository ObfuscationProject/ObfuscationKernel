#!/usr/bin/env python3
"""Run the System V object and Linux wire layout models."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='ok-linux-sysv-') as directory:
        executable = Path(directory) / 'sysv-tests'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        '-DOK_ARCH_TARGET_X86_64', '-I', str(root / 'include'),
                        str(root / 'tests/host/linux_sysv_tests.cpp'), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    main()

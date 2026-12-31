#!/usr/bin/env python3
"""Model rseq and xattr calls with mock user memory and a file service."""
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
    with tempfile.TemporaryDirectory(prefix='ok-linux-rseq-xattr-') as directory:
        executable = Path(directory) / 'rseq-xattr'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        '-DOK_ARCH_TARGET_X86_64', '-Iinclude', '-ffunction-sections', '-fdata-sections',
                        '-Wl,--gc-sections', 'tests/host/linux_rseq_xattr_tests.cpp', 'src/syscall/linux.cpp',
                        '-o', executable], cwd=root, check=True)
        subprocess.run([executable], check=True)


if __name__ == '__main__':
    main()

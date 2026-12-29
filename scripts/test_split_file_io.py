#!/usr/bin/env python3
"""Hosted syscall continuations and delayed ext4 checkpoints. No guest execution."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from test_fat_fs import sparse_fat32


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    sources = [root / 'tests/host/split_file_io_tests.cpp']
    for part in ('core', 'rescue', 'driver', 'fs', 'gui', 'interrupt', 'ipc', 'memory',
                 'net', 'posix', 'sched', 'smp', 'syscall', 'user'):
        sources.extend(path for path in sorted((root / 'src' / part).rglob('*.cpp'))
                       if path.name not in ('entry.cpp', 'kernel_main.cpp', 'runtime.cpp')
                       and path.parent.name != 'runtime')
    sources.extend(root / path for path in ('src/arch/arch.cpp', 'src/arch/terminal_power.cpp',
                                             'src/arch/x86_64/ops.cpp'))
    with tempfile.TemporaryDirectory(prefix='ok-split-file-') as scratch:
        binary = Path(scratch) / 'split-file-io'
        image = Path(scratch) / 'journal.img'
        subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-b', '1024', '-I', '256',
                        '-O', 'none,has_journal,extent,filetype,sparse_super,large_file,metadata_csum,dir_index',
                        '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-m', '0', image, '8M'], check=True)
        legacy = Path(scratch) / 'legacy.img'
        subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-b', '4096', '-I', '256',
                        '-O', 'none,extent,filetype,sparse_super,large_file', '-m', '0', legacy, '8M'], check=True)
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1', '-Wall', '-Wextra',
                        '-Wpedantic', '-Werror', '-pthread', '-ffunction-sections', '-fdata-sections',
                        '-Wl,--gc-sections', '-DOK_ARCH_TARGET_X86_64', '-DOK_LOCK_DEBUG', '-DOK_HOST_PATH_METRICS',
                        '-I', root / 'include', *sources, '-o', binary], check=True)
        fat = Path(scratch) / 'fat.img'
        sparse_fat32(fat)
        subprocess.run([binary, image, legacy, fat], check=True)


if __name__ == '__main__':
    main()

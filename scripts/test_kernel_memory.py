#!/usr/bin/env python3
"""Exercise the freestanding kernel memory functions under their own names (host model)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / 'kernel.o'
        app = Path(tmp) / 'memory'
        cxx = [os.environ.get('CXX', 'g++'), '-std=c++23', '-O2', '-Wall', '-Wextra', '-Werror']
        subprocess.run([*cxx, '-ffreestanding', '-ffunction-sections', '-fdata-sections',
                        '-DOK_ARCH_TARGET_X86_64', '-Iinclude', '-c', 'src/core/kernel_main.cpp',
                        '-o', obj], cwd=ROOT, check=True)
        # Keep host libc as the oracle. Calls emitted inside the kernel object
        # are renamed too, so recursion cannot silently resolve to libc.
        subprocess.run(['objcopy', '--prefix-symbols=kernel_', obj], check=True)
        subprocess.run([*cxx, 'tests/host/kernel_memory_tests.cpp', obj, '-Wl,--gc-sections', '-o', app],
                       cwd=ROOT, check=True)
        subprocess.run([app], check=True)


if __name__ == '__main__':
    main()

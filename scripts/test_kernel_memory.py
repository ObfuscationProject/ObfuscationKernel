#!/usr/bin/env python3
"""Exercise the freestanding kernel memory functions at the available hosted widths."""
import os
from pathlib import Path
import shlex
import signal
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def build_width(cxx, tmp, width):
    arch = 'I386' if width == 32 else 'X86_64'
    obj = tmp / 'kernel.o'
    app = tmp / 'memory'
    print(f'Kernel memory ({width}-bit host model)', flush=True)
    subprocess.run([*cxx, '-ffreestanding', '-ffunction-sections', '-fdata-sections',
                    f'-DOK_ARCH_TARGET_{arch}', '-Iinclude', '-c', 'src/core/kernel_main.cpp',
                    '-o', obj], cwd=ROOT, check=True)
    # Keep host libc as the oracle. Calls emitted inside the kernel object
    # are renamed too, so recursion cannot silently resolve to libc.
    subprocess.run(['objcopy', '--prefix-symbols=kernel_', obj], check=True)
    subprocess.run([*cxx, 'tests/host/kernel_memory_tests.cpp', obj, '-Wl,--gc-sections', '-o', app],
                   cwd=ROOT, check=True)
    return app


def main():
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        cxx = [*shlex.split(os.environ.get('CXX', 'g++')), '-std=c++23', '-O2', '-Wall', '-Wextra', '-Werror']
        native = struct.calcsize('P') * 8
        subprocess.run([build_width(cxx, tmp, native)], check=True)

        # Probe the hosted toolchain separately so a kernel build failure is fatal.
        other = 32 if native == 64 else 64
        cxx.append(f'-m{other}')
        probe = tmp / 'probe'
        source = f'#include <cstring>\nstatic_assert(sizeof(void*) * 8 == {other});\nint main() {{}}\n'
        result = subprocess.run([*cxx, '-x', 'c++', '-', '-o', probe], input=source, text=True, capture_output=True)
        if result.returncode:
            print(f'SKIP {other}-bit hosted toolchain unavailable: {result.stderr.strip()}')
            return
        app = build_width(cxx, tmp, other)
        try:
            result = subprocess.run([probe])
        except OSError as error:
            print(f'SKIP {other}-bit execution after build: {error}')
            return
        if result.returncode == -signal.SIGSYS:
            print(f'SKIP {other}-bit execution after build: host blocked the probe')
            return
        result.check_returncode()
        subprocess.run([app], check=True)


if __name__ == '__main__':
    main()

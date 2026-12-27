#!/usr/bin/env python3
"""Compile the idle timer paths and check their freestanding dependencies."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from test_ext4_owned import PROFILES, TARGET_FLAGS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--toolchain-root', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    flags = ['-std=c++23', '-ffreestanding', '-fno-exceptions', '-fno-stack-protector',
             '-fno-use-cxa-atexit', '-fno-threadsafe-statics', '-fno-pic', '-fno-pie',
             '-frtti', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Iinclude', '-Isrc',
             '-DOK_KERNEL_FREESTANDING', '-DOK_NATIVE_SIGNAL_RUNTIME']
    with tempfile.TemporaryDirectory(prefix='idle-timer-') as directory:
        for arch, triple, elf_class, endian, machine in PROFILES:
            prefix = args.toolchain_root.resolve() / triple / 'bin' / triple
            options = [*flags, *TARGET_FLAGS[arch], '-DOK_ARCH_TARGET_' + arch.upper()]
            if (root / 'src/arch' / arch / 'smp.cpp').is_file():
                options.append('-DOK_ARCH_SMP_START')
            units = ['tests/host/idle_timer_compile.cpp', 'src/arch/clock.cpp', 'src/interrupt/platform_irq.cpp']
            if arch == 'loongarch64':
                options.append('-msimd=none')
                units.append('src/arch/loongarch64/ops.cpp')
            if arch in ('i386', 'x86_64'):
                units.append(f'src/arch/{arch}/execution.cpp')
            for unit in units:
                obj = Path(directory) / (arch + '-' + Path(unit).stem + '.o')
                subprocess.run([f'{prefix}-g++', *options, '-c', unit, '-o', obj], cwd=root, check=True)
                header = obj.read_bytes()[:20]
                order = 'little' if endian == 1 else 'big'
                if (header[:6] != b'\x7fELF' + bytes([elf_class, endian])
                        or int.from_bytes(header[18:20], order) != machine):
                    raise RuntimeError(f'{unit}: wrong ELF target for {arch}')
                symbols = subprocess.check_output([f'{prefix}-nm', '-uC', obj], text=True)
                if arch == 'i386' and 'compare_exchange' in symbols:
                    raise RuntimeError(f'{unit}: i386 needs an unavailable compare-exchange helper')
                if arch == 'loongarch64' and unit.endswith('platform_irq.cpp'):
                    # Other paths in this object already call the interrupt operations.
                    code = subprocess.check_output([f'{prefix}-objdump', '-d', obj], text=True)
                    if 'csrxchg' in code:
                        raise RuntimeError(f'{unit}: direct LoongArch CSR exchange bypasses the interrupt operations')
                    for operation in ('save_and_disable_interrupts', 'restore_interrupts'):
                        if operation not in symbols:
                            raise RuntimeError(f'{unit}: idle must use the checked LoongArch {operation} operands')
            print('PASS freestanding idle timer', arch, flush=True)


if __name__ == '__main__':
    main()

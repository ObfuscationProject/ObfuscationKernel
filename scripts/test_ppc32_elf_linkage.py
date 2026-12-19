#!/usr/bin/env python3
"""Run the hosted model of the PPC ELF admission's dynamic linkage roles (scope=model)."""
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='ok-ppc-elf-linkage-') as directory:
        executable = Path(directory) / 'test'
        subprocess.run(['g++', '-std=c++23', '-O1', '-g', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        '-fsanitize=address,undefined', '-I' + str(root / 'include'),
                        str(root / 'tests/host/native_ppc32_elf_linkage_tests.cpp'), '-o', str(executable)],
                       check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    main()

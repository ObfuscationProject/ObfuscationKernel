#!/usr/bin/env python3
"""Run the hosted model of Linux dynamic-image admission on all ten profiles.

scope=model: the test synthesizes PT_INTERP main programs and ET_DYN
interpreters per profile, with negative controls. With --profile, --main-elf
and --interpreter-elf it also admits an actual musl PIE and its libc.so built by
ObfuscationOS. Admission is metadata parsing, not code loading or execution.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile')
    parser.add_argument('--main-elf', type=Path)
    parser.add_argument('--interpreter-elf', type=Path)
    args = parser.parse_args()
    fixtures = (args.profile, args.main_elf, args.interpreter_elf)
    if any(fixtures) and not all(fixtures):
        parser.error('--profile, --main-elf and --interpreter-elf go together')
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='ok-dynamic-elf-model-') as directory:
        executable = Path(directory) / 'test'
        subprocess.run(['g++', '-std=c++23', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        '-fno-exceptions', '-ffunction-sections', '-fdata-sections',
                        '-DOK_ARCH_TARGET_X86_64', '-I' + str(root / 'include'),
                        str(root / 'tests/host/linux_dynamic_exec_tests.cpp'),
                        str(root / 'src/sched/process.cpp'), '-Wl,--gc-sections', '-o', str(executable)],
                       check=True)
        command = [str(executable)]
        if args.profile:
            command += [args.profile, str(args.main_elf.resolve()), str(args.interpreter_elf.resolve())]
        subprocess.run(command, check=True)


if __name__ == '__main__':
    main()

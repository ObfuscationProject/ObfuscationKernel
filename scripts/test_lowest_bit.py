#!/usr/bin/env python3
"""The lowest set bit without libgcc.

A bit count the processor has no instruction for becomes a libgcc call, and on
rv64 libgcc's table is out of reach of the kernel's link address, so the image
does not link. Shared kernel code uses ok/core/lowest_bit.hpp; this runner
checks that header and refuses other run-time bit counts outside the
architecture directories. It does not link a kernel image.
"""
from pathlib import Path
import argparse
import os
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COUNT = re.compile(r'(std::(count[lr]_(zero|one)|popcount|bit_(width|ceil|floor))|__builtin_(ctz|clz|ffs|popcount)(l|ll|g)?)\s*\(')
CONSTANT = re.compile(r'\s*(static |inline )*constexpr \w+ \w+ = ')
# The header itself, and a constant expression.
ALLOWED = {'include/ok/core/lowest_bit.hpp', 'src/user/runtime/futex_buckets.hpp'}


def bit_counts() -> list[str]:
    found = []
    for top in ('include/ok', 'src'):
        for path in sorted((ROOT / top).rglob('*')):
            name = path.relative_to(ROOT).as_posix()
            if path.suffix not in ('.hpp', '.cpp', '.inc') or name in ALLOWED \
                    or name.startswith(('include/ok/arch/', 'src/arch/')):
                continue
            for number, line in enumerate(path.read_text(errors='surrogateescape').splitlines(), 1):
                if COUNT.search(line.split('//')[0]) and not CONSTANT.match(line):
                    found.append(f'{name}:{number}: {line.strip()}')
    return found


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    found = bit_counts()
    if found:
        raise SystemExit('run-time bit counts that may call libgcc; use ok::lowest_bit:\n' + '\n'.join(found))
    with tempfile.TemporaryDirectory(prefix='ok-lowest-bit-') as directory:
        executable = Path(directory) / 'lowest-bit'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        *(['-fsanitize=address,undefined'] if args.sanitize else []), '-I', str(ROOT / 'include'),
                        str(ROOT / 'tests/host/lowest_bit_tests.cpp'), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    main()

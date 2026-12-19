#!/usr/bin/env python3
"""Run the hosted load_module credential model; no module or user code executes."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='ok-module-control-') as directory:
        output = Path(directory) / 'model'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1' if args.sanitize else '-O2', '-g',
                        '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []),
                        '-I', str(root / 'include'), str(root / 'tests/host/module_control_tests.cpp'),
                        '-o', str(output)], check=True)
        subprocess.run([str(output)], check=True)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Check that signal frames carry every processor state a program may be in (i386, loongarch64, arm32 codecs)."""
from pathlib import Path
import argparse
import os
import shlex
import subprocess
import tempfile


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='ok-signal-frame-state-') as directory:
        program = Path(directory) / 'states'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', str(root / 'include'),
                        str(root / 'tests/host/signal_frame_state_tests.cpp'), '-o', str(program)], check=True)
        subprocess.run([str(program)], check=True)


if __name__ == '__main__':
    main()

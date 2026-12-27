#!/usr/bin/env python3
"""Hosted native power dispatch and shutdown coordinator (tests/host/native_power_dispatch_tests.cpp).

Runs test_native_shutdown_runtime.py --power: every mode, including a halt
after a UDP socket configured the link (closed, open or with frames still
queued for the NIC) and the refusals kept for TCP owners and a retired link.
The power runner is separate from the quarantined shared-memory modes of
test_native_shutdown_runtime.py. Mock trap/copy/mapping backends and a model
extension; no guest, NIC, hardware isolation or SMP evidence.
"""
from pathlib import Path
import argparse
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    runner = Path(__file__).resolve().with_name('test_native_shutdown_runtime.py')
    boundary = runner.parents[1] / 'tests/host/run_power_boundary_tests.py'
    subprocess.check_call([sys.executable, '-B', str(boundary)])
    command = [sys.executable, '-B', str(runner), '--power', '--output', str(args.output), '--cxx', args.cxx]
    if args.sanitize:
        command.append('--sanitize')
    return subprocess.call(command)


if __name__ == '__main__':
    raise SystemExit(main())

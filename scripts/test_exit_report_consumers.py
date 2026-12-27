#!/usr/bin/env python3
"""Check the exit-report SDK instructions against a read-only ObfuscationOS tree."""
import argparse
import ast
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
REPORT = re.compile(r'OK_(?:SMP_|IRQ_|TIMER_LATENCY|TIMERS|NET_TX|NET_WAITS|ENTRY_STACKS|NATIVE_(?:FRAMES|COW|SHARED_FILES_LEDGER))')


def consumers(os_root):
    for path in (os_root / 'scripts').rglob('*.py'):
        if REPORT.search(path.read_text()):
            yield path.stem
    # Several runners only import a validator. Follow the validator to its
    # frame or stack decoder, ignoring imports used just for SDK admission.
    tools = os_root / 'tools'
    for path in tools.glob('qualify_*.py'):
        source = path.read_text()
        if '--require-runtime-frames' in source:
            yield path.stem
        for node in ast.parse(source).body:
            if isinstance(node, ast.ImportFrom) and any(
                    name.name in ('validate_execution', 'inspect_terminal') for name in node.names):
                validator = (tools / f'{node.module}.py').read_text()
                if 'decode_frames(' in validator or 'decode_stacks(' in validator:
                    yield path.stem
    for path in (os_root / 'tests').rglob('*.py'):
        source = path.read_text()
        if 'serial.read_bytes(' in source and REPORT.search(source):
            yield path.stem


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--os-root', type=Path, required=True)
    args = parser.parse_args()
    names = set(consumers(args.os_root))
    if not {'test_clock_drift', 'qualify_object_pressure', 'qualify_native_init'} <= names:
        raise SystemExit('Missing clock, pressure or adoption consumer in the OS scan')
    guide = (ROOT / 'docs/modules/smp.md').read_text().split('### Evidence lines')[1].split('#### Report fields')[0]
    missing = sorted(name for name in names if f'`{name}`' not in guide and f'`tools/{name}`' not in guide)
    if missing or '--native_exit_reports=y' not in guide:
        raise SystemExit(f'Missing exit-report SDK instructions for {missing or sorted(names)}')
    print(f'PASS exit-report inventory consumers={len(names)} guest=0')


if __name__ == '__main__':
    main()

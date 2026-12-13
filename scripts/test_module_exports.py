#!/usr/bin/env python3
"""Run the SDK exporter's module export-table reader model (tests/host/module_exports_tests.py)."""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

if __name__ == '__main__':
    sys.exit(subprocess.run([sys.executable, '-B', str(ROOT / 'tests/host/module_exports_tests.py'), '-v']).returncode)

#!/usr/bin/env python3
"""Hosted address-space slot table test: growable and fixed tables, release_idle at shutdown retirement.

Bookkeeping over a counting table-page mock; no native execution.
"""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-space-table-") as directory:
        output = Path(directory) / "space-table"
        flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                        "-fno-exceptions", "-DOK_ARCH_TARGET_X86_64", *flags, f"-I{root / 'include'}",
                        str(root / "tests/host/space_table_tests.cpp"), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

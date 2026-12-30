#!/usr/bin/env python3
"""Run the opt-in native pressure model with host threads and mock translations."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="pressure-") as directory:
        binary = Path(directory) / "pressure"
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O1", "-pthread", "-Wall", "-Wextra",
                        "-Wpedantic", "-Werror", "-fno-exceptions", "-ffunction-sections", "-fdata-sections",
                        "-Wl,--gc-sections", "-DOK_MEMORY_PRESSURE", "-DOK_NATIVE_COW_FORK",
                        "-DOK_ENABLE_TEST_POINTS", "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG",
                        "-DOK_ARCH_TARGET_X86_64", "-Iinclude", "tests/host/native_vm_tests.cpp",
                        "src/sched/process.cpp", "src/memory/memory.cpp", "-o", str(binary)],
                       cwd=root, check=True)
        subprocess.run([str(binary), "--pressure-credit"], check=True)
        subprocess.run([str(binary), "--pressure"], check=True)
        subprocess.run([str(binary), "--pressure-turn"], check=True)


if __name__ == "__main__":
    main()

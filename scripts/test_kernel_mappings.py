#!/usr/bin/env python3
"""Hosted model of kernel virtual mappings for native modules (GPU plan K1 row 3).

Runs tests/host/kernel_mappings_tests.cpp over host-backed RAM with recording
backends: window allocation with guard pages, vmap of scattered and contiguous
page arrays, ioremap with page offsets and RAM refusals, ownership and stale
handles, retiring ranges that are not reused before every CPU flushed them
(purge with and without waiting, the flush timeout), direct-alias profiles
that refuse discontiguous arrays, record exhaustion, and the mapping table of
all ten profiles (ok/arch/kernel_mappings.hpp). A second build defines
OK_HOSTED_LOCK_MODEL and OK_LOCK_DEBUG and races host threads standing in for
CPUs over the window. scope=model: no entry is translated and no TLB is
flushed; the in-guest module-mappings test point is the execution check.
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
    with tempfile.TemporaryDirectory(prefix="ok-kernel-mappings-") as directory:
        flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
        for name, defines in (("kernel-mappings", []),
                              ("kernel-mappings-race", ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread"])):
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-fno-exceptions", *flags, *defines, f"-I{root / 'include'}",
                str(root / "tests/host/kernel_mappings_tests.cpp"), str(root / "src/memory/kernel_mappings.cpp"),
                str(root / "src/memory/module_memory.cpp"), str(root / "src/memory/slab.cpp"),
                str(root / "src/memory/physical_map.cpp"), str(root / "src/memory/memory.cpp"), "-o", str(output)],
                check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Hosted model of kernel memory for native modules (GPU plan K1 rows 1, 2 and 6).

Runs tests/host/module_memory_tests.cpp over host-backed RAM: per-module heap and
page accounts, page-run references across owners, physical lookups with a
direct-map offset, the DMA cache-operation plan with a recording non-coherent
policy and a coherent one, coherent buffers, and the DMA policy tables of all ten
profiles (ok/arch/dma.hpp). A second build defines OK_HOSTED_LOCK_MODEL and
OK_LOCK_DEBUG and races host threads standing in for CPUs over shared run
references and per-module allocations. scope=model: no device performs DMA and
no cache instruction runs; the in-guest module-services test point is the
execution check.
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
    with tempfile.TemporaryDirectory(prefix="ok-module-memory-") as directory:
        flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
        for name, defines in (("module-memory", []),
                              ("module-memory-race", ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread"])):
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-fno-exceptions", *flags, *defines, f"-I{root / 'include'}",
                str(root / "tests/host/module_memory_tests.cpp"), str(root / "src/memory/module_memory.cpp"),
                str(root / "src/memory/slab.cpp"), str(root / "src/memory/physical_map.cpp"),
                str(root / "src/memory/memory.cpp"), "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

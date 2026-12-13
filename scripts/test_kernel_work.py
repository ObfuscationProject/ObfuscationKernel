#!/usr/bin/env python3
"""Hosted model test for kernel work without the big kernel lock (ok/smp/kernel_work.hpp).

The kernel lock checks, the mode bits, the free-work evidence and the free-call retry
request. Model coverage only: host threads stand in for CPUs; no syscall, user process,
interrupt or AP executes. Built with OK_LOCK_DEBUG (lock checks) and again without it.
"""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def build_and_run(args, root, directory, name, defines):
    output = Path(directory) / name
    # A sanitizer report must fail the run, not just print.
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else []
    subprocess.run([
        *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
        "-fno-exceptions", "-pthread", *flags, *defines, f"-I{root / 'include'}", f"-I{root / 'src'}",
        str(root / "tests/host/kernel_work_tests.cpp"), str(root / "src/arch/x86_64/ops.cpp"),
        "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--output", type=Path, help="keep the binaries here instead of a temporary directory")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-kernel-work-") as scratch:
        directory = args.output or Path(scratch)
        directory.mkdir(parents=True, exist_ok=True)
        build_and_run(args, root, directory, "kernel-work-release", [])
        build_and_run(args, root, directory, "kernel-work-debug", ["-DOK_LOCK_DEBUG"])


if __name__ == "__main__":
    main()

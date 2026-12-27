#!/usr/bin/env python3
"""Hosted RCU model with real ranked locks and simulated CPUs. No AP or trap runs."""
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
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-rcu-") as directory:
        for name, defines in (("up", []), ("smp", ["-DOK_HOSTED_LOCK_MODEL"]),
                              ("debug", ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG"])):
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-fno-exceptions", "-pthread", *flags, *defines, f"-I{root / 'include'}",
                str(root / "tests/host/rcu_tests.cpp"), str(root / "src/arch/x86_64/ops.cpp"),
                str(root / "src/interrupt/platform_irq.cpp"), str(root / "src/interrupt/interrupt.cpp"),
                "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

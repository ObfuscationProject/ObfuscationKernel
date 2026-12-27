#!/usr/bin/env python3
"""Test hardware-counter conversion and the calibration against a clock chip's seconds."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-clock-counter-") as directory:
        flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
        for name in ("clock_counter", "second_reference"):
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra",
                "-Wpedantic", "-Werror", "-fno-exceptions", "-pthread", *flags,
                f"-I{root / 'include'}", str(root / f"tests/host/{name}_tests.cpp"),
                "-o", str(output),
            ], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

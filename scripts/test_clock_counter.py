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

        # Sanitizer shadow memory may occupy the guest's fixed clock range.
        model = [*flags, "-DOK_CLOCK_SANITIZER"] if args.sanitize else []
        text = Path(directory) / "clock.o"
        common = [*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra",
                  "-Wpedantic", "-Werror", "-fno-exceptions", f"-I{root / 'include'}"]
        subprocess.run([*common, "-fno-tree-vectorize", "-fno-stack-protector",
                        "-c", root / "src/arch/user_clock_code.cpp", "-o", text], check=True)
        for name, sources in (("user_clock", []), ("clock_pages", ["src/sched/process.cpp", "src/memory/memory.cpp"])):
            output = Path(directory) / name
            subprocess.run([
                *common, *model, "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                str(root / f"tests/host/{name}_tests.cpp"), *(str(root / path) for path in sources),
                text, "-o", str(output),
            ], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

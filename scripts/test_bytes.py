#!/usr/bin/env python3
"""Host RAM, paged ring and checksum models. No target instructions are emulated."""
import os
from pathlib import Path
import platform
import re
import shlex
import subprocess
import tempfile


def check_freestanding(root, cxx, profile):
    x86 = platform.machine() in ("x86_64", "i386", "i686", "amd64")
    flags = ["-mno-sse", "-mno-sse2", "-mno-mmx"] if x86 else []
    assembly = subprocess.run(
        [*cxx, "-std=c++23", "-O2", "-ffreestanding", "-fno-tree-vectorize", *flags,
         "-DOK_ARCH_TARGET_" + profile, "-Iinclude", "-S", "tests/host/bytes_freestanding.cpp", "-o", "-"],
        cwd=root, check=True, stdout=subprocess.PIPE, text=True).stdout
    if re.search(r"\b_*(?:memcpy|memmove|memset|__atomic_\w+)\b", assembly):
        raise SystemExit(f"{profile} RAM primitives require external helpers")
    if x86 and profile == "X86_64":
        for instruction in ("movs", "stos"):
            if not re.search(r"rep\s+" + instruction + "[ql]", assembly):
                raise SystemExit(f"missing x86 word {instruction}")


def main():
    root = Path(__file__).resolve().parents[1]
    cxx = shlex.split(os.environ.get("CXX", "g++"))
    with tempfile.TemporaryDirectory(prefix="ok-bytes-") as directory:
        for profile in ("X86_64", "PPC"):
            check_freestanding(root, cxx, profile)
            binary = Path(directory) / profile
            subprocess.run([*cxx, "-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
                            "-fsanitize=undefined,alignment", "-fno-sanitize-recover=all",
                            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                            "-DOK_ARCH_TARGET_" + profile, "-Iinclude", "tests/host/bytes_tests.cpp",
                            "-o", str(binary)], cwd=root, check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()

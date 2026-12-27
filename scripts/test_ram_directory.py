#!/usr/bin/env python3
"""RAM lookup and retirement with simulated CPUs and the kernel RCU service."""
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
    sources = ("tests/host/ram_directory_tests.cpp", "src/fs/vfs.cpp", "src/core/module_tasks.cpp",
               "src/smp/smp.cpp", "src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp")
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
             "-fno-pie", "-no-pie"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-ram-directory-") as directory:
        exe = Path(directory) / "lookup"
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-pthread",
                        "-DOK_ARCH_TARGET_X86_64", "-DOK_RAM_DIRECTORY_INDEX", "-DOK_HOSTED_LOCK_MODEL",
                        "-DOK_LOCK_DEBUG", "-fno-access-control", *flags, "-I" + str(root / "include"),
                        *(root / source for source in sources), "-o", exe], check=True)
        env = os.environ.copy()
        if args.sanitize:
            # LeakSanitizer cannot inspect threads on ptraced hosts.
            env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
        subprocess.run([exe], timeout=60, check=True, env=env)


if __name__ == "__main__":
    main()

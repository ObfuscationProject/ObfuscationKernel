#!/usr/bin/env python3
"""Hosted models of the window service (docs/modules/window-service.md).

tests/host/window_service_tests.cpp: the service's state alone (roles, desktops,
stacking, limits, buffer ownership, events, random request sequences), then the
/dev/windows node over the module file table, page runs and PTYs. Built twice:
as it is, and with the real spin locks, lock order checks and threads as CPUs.

scope=model: no trap and no page table; the ObfuscationOS guest probe is the
execution check.
"""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ("tests/host/window_service_tests.cpp", *sorted((ROOT / "src/window").glob("*.cpp")),
           "src/sched/scheduler.cpp", "src/sched/descriptions.cpp", "src/sched/process.cpp",
           "src/net/native_udp.cpp", "src/fs/vfs.cpp",
           "src/memory/module_memory.cpp", "src/memory/slab.cpp", "src/memory/memory.cpp", "src/syscall/linux.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true",
                        help="address and undefined behaviour; the race build gets the thread sanitizer")
    args = parser.parse_args()
    root = ROOT
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-ffreestanding", "-fsyntax-only",
                    "-Wall", "-Wextra", "-Werror", f"-I{root / 'include'}",
                    str(root / "tests/native/window_wire_compile.c")], check=True)
    flags = ["-std=c++23", "-O1", "-g", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-ffunction-sections",
             "-fdata-sections", "-Wl,--gc-sections", "-DOK_ARCH_TARGET_X86_64", f"-I{root / 'include'}"]
    race = ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread"]
    builds = (("window-service", [], "address,undefined"), ("window-service-race", race, "thread"))
    with tempfile.TemporaryDirectory(prefix="ok-window-service-") as directory:

        def check(build):
            name, extra, sanitizer = build
            output = Path(directory) / name
            sanitize = [f"-fsanitize={sanitizer}", "-fno-omit-frame-pointer"] if args.sanitize else []
            # GCC warns about the scheduler's atomic fences under TSan.
            if sanitize and sanitizer == "thread" and "clang" not in args.cxx:
                sanitize.append("-Wno-error=tsan")
            subprocess.run([*shlex.split(args.cxx), *flags, *extra, *sanitize,
                            *(str(root / source) for source in SOURCES), "-o", str(output)], check=True)
            # The thread sanitizer cannot place its shadow under full address randomization.
            launcher = ["setarch", "-R"] if sanitize and sanitizer == "thread" else []
            subprocess.run([*launcher, str(output)], check=True)

        for build in builds:
            check(build)


if __name__ == "__main__":
    main()

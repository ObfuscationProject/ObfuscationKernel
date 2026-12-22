#!/usr/bin/env python3
"""Hosted models of pathname UNIX sockets on the real scheduler, VFS and POSIX
sources: socket nodes and their references, endpoint ownership, the listener
queue and what a full one tells a connect, and the ten-profile system call
adapter. They are models and give no hardware evidence; blocking, signals and
CPUs are covered by ObfuscationOS scripts/test_unix_waits.py."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ("src/fs/ext4_recovery.cpp", "src/memory/memory.cpp", "src/net/native_udp.cpp", "src/sched/scheduler.cpp",
           "src/sched/descriptions.cpp", "src/sched/process.cpp", "src/posix/posix.cpp", "src/posix/fd.cpp",
           "src/posix/path.cpp", "src/posix/process.cpp", "src/fs/vfs.cpp", "src/driver/driver.cpp", "src/smp/smp.cpp",
           "src/arch/arch.cpp", "src/arch/x86_64/ops.cpp", "src/syscall/linux.cpp",
           "tests/host/ext4_realtime_model.cpp")
SUITES = ("vfs_socket_path_tests.cpp", "unix_path_owner_tests.cpp", "unix_pathname_syscall_tests.cpp")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    flags = ["-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-pie", "-ffunction-sections",
             "-fdata-sections", "-DOK_ARCH_TARGET_X86_64", f"-I{ROOT / 'include'}"]
    link = ["-no-pie", "-Wl,--gc-sections"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        link += ["-fsanitize=address,undefined"]
    with tempfile.TemporaryDirectory(prefix="ok-unix-pathname-") as directory:
        output = Path(directory)

        def compiled(source: str) -> Path:
            target = output / (source.replace("/", "_") + ".o")
            subprocess.run([args.cxx, *flags, "-c", str(ROOT / source), "-o", str(target)], check=True)
            return target

        with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
            runtime = list(pool.map(compiled, RUNTIME))
            suites = list(pool.map(compiled, (f"tests/host/{suite}" for suite in SUITES)))
        for suite in suites:
            program = output / suite.stem
            subprocess.run([args.cxx, str(suite), *map(str, runtime), *link, "-Wl,--no-as-needed", "-l:libext2fs.so.2",
                            "-lpthread", "-o", str(program)], check=True)
            subprocess.run([str(program)], check=True, timeout=300, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    main()

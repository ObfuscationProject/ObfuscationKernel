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
    option = (root / "xmake.lua").read_text().partition('option("ram_directory_index")')[2].partition("option_end()")[0]
    if "set_default(false)" not in option:
        raise RuntimeError("RAM directory indexes must be opt-in")
    sources = ("tests/host/ram_directory_tests.cpp", "src/fs/vfs.cpp",
               "src/smp/smp.cpp", "src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp")
    sources += ("src/core/module_tasks.cpp", "src/posix/posix.cpp", "src/posix/fd.cpp", "src/posix/path.cpp",
               "src/sched/scheduler.cpp", "src/sched/descriptions.cpp", "src/sched/process.cpp",
               "src/driver/driver.cpp", "src/memory/memory.cpp", "src/net/native_udp.cpp")
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
             "-fno-pie", "-no-pie"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-ram-directory-") as directory:
        exe = Path(directory) / "lookup"
        env = os.environ.copy()
        if args.sanitize:
            # LeakSanitizer cannot inspect threads on ptraced hosts.
            env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
        for options in ([], ["-DOK_RAM_DIRECTORY_INDEX"]):
            subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-pthread",
                            "-DOK_ARCH_TARGET_X86_64", "-DOK_HOST_PATH_METRICS", *options, "-DOK_HOSTED_LOCK_MODEL",
                            "-DOK_LOCK_DEBUG", "-fno-access-control", *flags, "-I" + str(root / "include"),
                            *(root / source for source in sources), "-o", exe], check=True)
            output = subprocess.check_output([exe], timeout=60, text=True, env=env)
            print(output, end="", flush=True)
            if options:
                report = next(line for line in output.splitlines() if line.startswith("RAM directory model:"))
                sizes = dict(field.split("=") for field in report.split() if "=" in field)
                if not 32 * int(sizes["index"]) == int(sizes["max_charge"]) < int(sizes["pool"]) <= 128 * 1024:
                    raise RuntimeError(f"invalid RAM directory pool accounting: {report}")


if __name__ == "__main__":
    main()

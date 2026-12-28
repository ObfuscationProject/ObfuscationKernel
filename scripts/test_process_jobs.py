#!/usr/bin/env python3
"""Exercise process job storage and publication with hosted CPU locks."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-process-jobs-") as directory:
        output = Path(directory) / "jobs"
        subprocess.run([*shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O2",
                        "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-pthread",
                        "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-DOK_ARCH_TARGET_X86_64",
                        "-Iinclude", "tests/host/process_jobs_tests.cpp", "-o", output],
                       check=True, cwd=root)
        subprocess.run([output], check=True)
        sources = ["tests/host/scheduler_jobs_tests.cpp", "src/core/module_tasks.cpp",
                   "src/sched/scheduler.cpp", "src/sched/descriptions.cpp", "src/sched/process.cpp",
                   "src/memory/memory.cpp", "src/net/native_udp.cpp", "src/fs/vfs.cpp",
                   "src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp"]
        subprocess.run([*shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O1",
                        "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-pthread",
                        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-DOK_ARCH_TARGET_X86_64",
                        "-Iinclude", *sources, "-o", output], check=True, cwd=root)
        subprocess.run([output], check=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Hosted Linux queue ABI on ten profiles and x86_64 runtime with mock user copies."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    flags = [*shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O0",
             "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-ffunction-sections",
             "-fdata-sections", "-Wl,--gc-sections", "-DOK_ENABLE_TEST_POINTS=1",
             "-DOK_ARCH_TARGET_X86_64", "-Iinclude"]
    units = ["src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp"]
    for directory in ("core", "rescue", "driver", "fs", "gui", "interrupt", "ipc", "memory",
                      "net", "posix", "sched", "smp", "syscall", "user"):
        units.extend(str(p.relative_to(root)) for p in sorted((root/"src"/directory).rglob("*.cpp"))
                     if p.name not in ("entry.cpp", "kernel_main.cpp", "runtime.cpp")
                     and p.parent.name != "runtime")
    with tempfile.TemporaryDirectory(prefix="ok-mqueue-") as temp:
        for name, sources in (("linux_mqueue_abi", []), ("linux_mqueue", units)):
            binary = Path(temp)/name
            subprocess.run([*flags, f"tests/host/{name}_tests.cpp", *sources, "-o", binary],
                           cwd=root, check=True)
            subprocess.run([binary], cwd=root, check=True)
            print("PASS", name, flush=True)


if __name__ == "__main__":
    main()

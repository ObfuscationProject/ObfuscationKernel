#!/usr/bin/env python3
"""Hosted audio models. No DMA, guest or interrupt execution."""
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1]
    flags = ["-std=c++23", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-O1",
             "-fno-exceptions", "-DOK_ARCH_TARGET_X86_64", "-Iinclude"]
    with tempfile.TemporaryDirectory(prefix="audio-") as directory:
        def run(name, *sources):
            path = Path(directory) / name
            subprocess.run([*shlex.split(os.getenv("CXX", "g++")), *flags, *sources, "-o", path],
                           cwd=root, check=True)
            subprocess.run([path], check=True)

        run("service", "tests/host/audio_tests.cpp", "src/core/audio_attach.cpp")
        run("node", "tests/host/audio_node_tests.cpp", "src/audio/node.cpp", "src/syscall/linux.cpp",
            "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread", "-ffunction-sections",
            "-fdata-sections", "-Wl,--gc-sections")


if __name__ == "__main__":
    main()

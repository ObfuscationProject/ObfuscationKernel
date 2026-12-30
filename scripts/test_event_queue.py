#!/usr/bin/env python3
"""Hosted model of an event queue's operation table and the C layout of its records.

scope=model: no attempt, user copy or wait runs. tests/linux/event_queue.c does that in a guest."""
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="event-queue-") as directory:
        def run(name, compiler, *arguments):
            path = Path(directory) / name
            subprocess.run([*shlex.split(compiler), "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-Iinclude", *arguments,
                            "-o", path], cwd=root, check=True)
            subprocess.run([path], check=True)

        run("wire", os.getenv("CC", "gcc"), "-std=c11", "tests/host/event_queue_uapi_tests.c")
        run("table", os.getenv("CXX", "g++"), "-std=c++23", "-O1", "-DOK_ARCH_TARGET_X86_64",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "tests/host/event_queue_tests.cpp",
            "src/memory/memory.cpp")


if __name__ == "__main__":
    main()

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


if __name__ == "__main__":
    main()

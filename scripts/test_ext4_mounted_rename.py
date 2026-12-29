#!/usr/bin/env python3
"""Hosted model of rename, creation and removal through the mounted ext4 provider.

Model coverage only: an in-memory device and host threads for CPUs. The clean
image comes from make_clean_ext4_fixture.py and is not changed. e2fsck checks the
image after the first renames, a restart and the later name changes.
"""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

SOURCES = ("tests/host/ext4_mounted_rename_tests.cpp", "src/fs/vfs.cpp", "src/fs/ext4_recovery.cpp",
           "src/memory/memory.cpp",
           "tests/host/ext4_realtime_model.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clean-image", required=True, type=Path)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-ext4-rename-") as scratch:
        binary = Path(scratch) / "mounted-rename"
        image = Path(scratch) / "renamed.img"
        # Section collection drops the VFS callers of services this model does not link.
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O1", "-g", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                        "-pthread", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "-DOK_ARCH_TARGET_X86_64", *flags, f"-I{root / 'include'}",
                        *(str(root / source) for source in SOURCES), "-Wl,-l:libext2fs.so.2", "-o", str(binary)],
                       check=True)
        subprocess.run([str(binary), str(args.clean_image), str(image)], check=True)
        subprocess.run(["e2fsck", "-fn", str(image)], check=True)


if __name__ == "__main__":
    main()

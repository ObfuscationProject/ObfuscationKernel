#!/usr/bin/env python3
"""Hosted model of two mounted volumes over one raw block queue.

Pairs of ext4, FAT32 and exFAT write and sync at queue depth 1, 2 and 32 and
without tagged I/O, while one of them meets a medium error or is removed.
Also force individual refusals during block sessions, SimpleFS operations,
cache transfers and ext4 recovery. Host threads stand in for CPUs. No transport or guest executes.
"""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

SOURCES = (
    "src/fs/simplefs.cpp", "src/fs/storage.cpp", "src/fs/ext4_recovery.cpp",
    "tests/host/shared_queue_tests.cpp", "src/fs/fat.cpp", "src/fs/fat_fs.cpp", "src/fs/vfs.cpp",
    "src/fs/ext4_fs.cpp", "src/fs/ext4_journal.cpp", "src/fs/ext4_extent_tree.cpp",
    "src/fs/ext4_htree.cpp", "src/fs/ext4_page_cache.cpp", "src/fs/ext4_inline.cpp",
    "tests/host/ext4_realtime_model.cpp", "src/fs/page_cache.cpp",
    "src/memory/memory.cpp", "src/memory/slab.cpp", "src/memory/physical_map.cpp",
    "src/smp/smp.cpp", "src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true", help="AddressSanitizer and UBSan")
    parser.add_argument("--tsan", action="store_true", help="ThreadSanitizer instead")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    flags = ["-fsanitize=thread"] if args.tsan else ["-fsanitize=address,undefined"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-shared-queue-") as temporary:
        work = Path(temporary)
        binary, image = work / "shared-queue", work / "ext4.img"
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "-b", "4096", "-I", "256",
                        "-O", "none,has_journal,extent,filetype,sparse_super,large_file,metadata_csum,dir_index",
                        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-m", "0", str(image), "8M"], check=True)
        subprocess.run([
            *shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-DOK_ARCH_TARGET_X86_64", "-DOK_LOCK_DEBUG", "-DOK_HOSTED_LOCK_MODEL",
            "-pthread", "-Iinclude", *flags, *SOURCES, "-o", binary,
        ], check=True, cwd=root)
        launcher = ["setarch", "-R"] if args.tsan else []
        subprocess.run([*launcher, binary, image], check=True)


if __name__ == "__main__":
    main()

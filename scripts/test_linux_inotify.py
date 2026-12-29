#!/usr/bin/env python3
"""Exercise RAM, ext4 and FAT notifications with all ten Linux record layouts."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from test_fat_fs import sparse_fat32

SOURCES = (
    "tests/host/linux_inotify_tests.cpp", "tests/host/ext4_realtime_model.cpp",
    "src/sched/scheduler.cpp", "src/sched/descriptions.cpp", "src/sched/process.cpp",
    "src/memory/memory.cpp", "src/memory/slab.cpp", "src/memory/physical_map.cpp",
    "src/posix/posix.cpp", "src/posix/fd.cpp", "src/posix/path.cpp", "src/posix/process.cpp",
    "src/fs/vfs.cpp", "src/fs/ext4_fs.cpp", "src/fs/ext4_journal.cpp",
    "src/fs/ext4_extent_tree.cpp", "src/fs/ext4_htree.cpp", "src/fs/ext4_page_cache.cpp",
    "src/fs/ext4_inline.cpp", "src/fs/page_cache.cpp", "src/net/native_udp.cpp",
    "src/fs/fat.cpp", "src/fs/fat_fs.cpp",
    "src/driver/driver.cpp", "src/smp/smp.cpp", "src/arch/arch.cpp",
    "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp", "src/syscall/linux.cpp",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-inotify-") as work:
        binary = Path(work) / "inotify"
        image = Path(work) / "ext4.img"
        durable = Path(work) / "journal.img"
        subprocess.run([
            *shlex.split(args.cxx), "-std=c++23", "-O1" if args.sanitize else "-O0",
            "-Wall", "-Wextra", "-Wpedantic", "-Werror",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            *(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []),
            "-pthread", "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG",
            "-DOK_ARCH_TARGET_X86_64", "-DOK_HOST_PATH_METRICS", "-Iinclude",
            *SOURCES, "-o", str(binary),
        ], cwd=root, check=True)
        subprocess.run([
            "mke2fs", "-q", "-t", "ext4", "-b", "4096", "-I", "256",
            "-O", "none,extent,filetype,sparse_super,large_file",
            "-E", "lazy_itable_init=0", "-m", "0", str(image), "16M",
        ], check=True)
        subprocess.run([
            "mke2fs", "-q", "-t", "ext4", "-b", "4096", "-I", "256",
            "-O", "none,has_journal,extent,filetype,sparse_super,large_file,metadata_csum,dir_index",
            "-E", "lazy_itable_init=0,lazy_journal_init=0", "-m", "0", str(durable), "16M",
        ], check=True)
        volume = Path(work) / "fat.img"
        sparse_fat32(volume)
        subprocess.run([str(binary), str(image), str(durable), str(volume)], check=True)


if __name__ == "__main__":
    main()

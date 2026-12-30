#!/usr/bin/env python3
"""Hosted model: names on ext4 against a reference model under eviction, a full disk, I/O errors and several CPUs.

Every volume is made by mke2fs and checked by e2fsck. The random sequences are
fixed; --seed selects others. Host threads stand in for CPUs and a memory disk
for the medium. No transport or guest executes.
"""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

SOURCES = (
    "tests/host/ext4_reliability_tests.cpp", "src/fs/vfs.cpp", "src/fs/ext4_fs.cpp", "src/fs/ext4_journal.cpp",
    "src/fs/ext4_extent_tree.cpp", "src/fs/ext4_htree.cpp", "src/fs/ext4_page_cache.cpp", "src/fs/ext4_inline.cpp",
    "tests/host/ext4_realtime_model.cpp", "src/fs/page_cache.cpp",
    "src/memory/memory.cpp", "src/memory/slab.cpp", "src/memory/physical_map.cpp",
    "src/smp/smp.cpp", "src/arch/arch.cpp", "src/arch/terminal_power.cpp", "src/arch/x86_64/ops.cpp",
)
# A fixed hash seed puts every name into the same leaf in each run.
IDENTITY = "3f1c7a52-9d04-4b6e-8a17-52c0e9d86b31"
PLAIN = "none,extent,filetype,sparse_super,large_file"
JOURNAL = PLAIN + ",has_journal,dir_index"
# Name: block size, features, inodes.
VOLUMES = {
    "no-journal": (1024, PLAIN, 1024),
    "plain-journal": (1024, JOURNAL, 1024),
    "checksums": (1024, JOURNAL + ",metadata_csum", 1024),
    "inline-data": (1024, JOURNAL + ",metadata_csum,ext_attr,inline_data", 1024),
    "large-blocks": (4096, JOURNAL + ",metadata_csum,flex_bg,extra_isize", 1024),
    "legacy-hash": (1024, JOURNAL + ",metadata_csum", 1024),
    "few-inodes": (1024, JOURNAL + ",metadata_csum", 128),
    "few-inodes-plain": (1024, PLAIN, 128),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true", help="AddressSanitizer and UBSan")
    parser.add_argument("--tsan", action="store_true", help="ThreadSanitizer instead")
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    flags = ["-fsanitize=thread"] if args.tsan else ["-fsanitize=address,undefined"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-ext4-reliability-") as temporary:
        work = Path(temporary)
        for name, (block, features, inodes) in VOLUMES.items():
            image = work / f"{name}.img"
            journal = ["-J", "size=1" if block == 1024 else "size=4"] if "has_journal" in features else []
            subprocess.run(["mke2fs", "-q", "-t", "ext4", "-b", str(block), "-I", "256", "-O", features, *journal,
                            "-N", str(inodes), "-U", IDENTITY,
                            "-E", f"lazy_itable_init=0,lazy_journal_init=0,hash_seed={IDENTITY}", "-m", "0", str(image),
                            "4M" if block == 1024 else "12M"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["tune2fs", "-E", "hash_alg=legacy", str(work / "legacy-hash.img")], check=True,
                       stdout=subprocess.DEVNULL)
        binary = work / "ext4-reliability"
        subprocess.run([
            *shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O2", "-g",
            "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-DOK_ARCH_TARGET_X86_64", "-DOK_LOCK_DEBUG", "-DOK_HOSTED_LOCK_MODEL",
            "-pthread", "-Iinclude", *flags, *SOURCES, "-o", binary,
        ], check=True, cwd=root)
        launcher = ["setarch", "-R"] if args.tsan else []
        subprocess.run([*launcher, binary, work, str(args.seed)], check=True)


if __name__ == "__main__":
    main()

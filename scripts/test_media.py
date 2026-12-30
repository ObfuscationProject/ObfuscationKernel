#!/usr/bin/env python3
"""Hosted interchange media and ordered block-write model."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--foreign-only", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    sources = [
        "tests/host/media_tests.cpp", "src/fs/volume.cpp", "src/fs/iso9660.cpp",
        "src/fs/fat.cpp", "src/fs/fat_fs.cpp", "src/fs/vfs.cpp",
        "src/fs/ext4_fs.cpp", "src/fs/ext4_journal.cpp", "src/fs/ext4_extent_tree.cpp",
        "src/fs/ext4_htree.cpp", "src/fs/ext4_page_cache.cpp", "src/fs/ext4_inline.cpp",
        "tests/host/ext4_realtime_model.cpp", "src/fs/page_cache.cpp",
        "src/memory/memory.cpp", "src/memory/slab.cpp", "src/memory/physical_map.cpp",
        "src/smp/smp.cpp", "src/arch/arch.cpp", "src/arch/terminal_power.cpp",
        "src/arch/x86_64/ops.cpp",
    ]
    with tempfile.TemporaryDirectory(prefix="ok-media-") as temporary:
        work = Path(temporary)
        binary = work / "media"
        subprocess.run([
            *shlex.split(os.environ.get("CXX", "g++")), "-std=c++23", "-O0",
            "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-ffunction-sections",
            "-fdata-sections", "-Wl,--gc-sections", "-DOK_ARCH_TARGET_X86_64",
            "-DOK_LOCK_DEBUG", "-DOK_HOSTED_LOCK_MODEL", "-pthread", "-Iinclude", *sources, "-o", binary,
        ], check=True, cwd=root)
        if args.foreign_only:
            subprocess.run([binary, "foreign"], check=True)
            return
        subprocess.run([binary], check=True)
        for program in ("mkfs.exfat", "mkfs.vfat", "genisoimage"):
            tool = shutil.which(program)
            if not tool:
                print("SKIP", program, "(not installed)")
                continue
            image = work / (program + ".img")
            if program == "genisoimage":
                folder = work / "files"
                folder.mkdir()
                (folder / "Mixed Name.txt").write_bytes(b"sample")
                for flags in (["-J"], ["-R", "-J"]):
                    subprocess.run([tool, *flags, "-V", "MEDIA", "-o", image, folder], check=True)
                    subprocess.run([binary, program, image], check=True)
            else:
                with image.open("wb") as file:
                    file.truncate(64 << 20)
                flags = ["-F", "32", "-n", "MEDIA"] if program == "mkfs.vfat" else ["-L", "MEDIA"]
                subprocess.run([tool, *flags, image], check=True)
                subprocess.run([binary, program, image], check=True)
                checker = shutil.which("fsck.fat" if program == "mkfs.vfat" else "fsck.exfat")
                if checker:
                    subprocess.run([checker, "-n", image], check=True)


if __name__ == "__main__":
    main()

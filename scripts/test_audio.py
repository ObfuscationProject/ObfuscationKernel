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
             "-fno-exceptions", "-Iinclude"]
    with tempfile.TemporaryDirectory(prefix="audio-") as directory:
        def run(name, *sources):
            path = Path(directory) / name
            subprocess.run([*shlex.split(os.getenv("CXX", "g++")), *flags, "-DOK_ARCH_TARGET_X86_64", *sources, "-o", path],
                           cwd=root, check=True)
            subprocess.run([path], check=True)

        wire = Path(directory) / "wire"
        subprocess.run([*shlex.split(os.getenv("CC", "gcc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Iinclude", "tests/host/audio_uapi_tests.c", "-o", wire], cwd=root, check=True)
        subprocess.run([wire], check=True)
        for arch in ("i386", "x86_64", "aarch64", "arm32", "rv64", "rv32", "loongarch64", "mips", "mips64", "ppc"):
            big = int(arch in ("mips", "mips64", "ppc"))
            subprocess.run([*shlex.split(os.getenv("CXX", "g++")), *flags, "-fsyntax-only",
                            "-DOK_NATIVE_MODULE_BUILD", "-DOK_ARCH_TARGET_" + arch.upper(),
                            f"-DOK_AUDIO_BIG_ENDIAN={big}", "tests/host/audio_driver_compile.cpp"],
                           cwd=root, check=True)
        print("PASS audio C layout and hosted driver declarations for ten profiles", flush=True)
        run("irq", "tests/host/audio_irq_tests.cpp", "src/interrupt/platform_irq.cpp", "src/interrupt/interrupt.cpp",
            "-DOK_LOCK_DEBUG", "-DOK_HOSTED_LOCK_MODEL", "-pthread")
        memory = ["src/memory/module_memory.cpp", "src/memory/slab.cpp", "src/memory/memory.cpp"]
        node = Path(directory) / "node.o"
        subprocess.run([*shlex.split(os.getenv("CXX", "g++")), *flags, "-DOK_ARCH_TARGET_X86_64",
                        "-Wframe-larger-than=1024", "-c", "src/audio/node.cpp", "-o", node], cwd=root, check=True)
        run("service", *memory, "tests/host/audio_tests.cpp", "src/core/audio_attach.cpp", node, "src/syscall/linux.cpp",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections")
        run("node", *memory, "tests/host/audio_node_tests.cpp", "src/audio/node.cpp", "src/syscall/linux.cpp",
            "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread", "-ffunction-sections",
            "-fdata-sections", "-Wl,--gc-sections")


if __name__ == "__main__":
    main()

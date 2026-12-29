#!/usr/bin/env python3
"""Hosted model test of the PCI configuration facility (include/ok/arch/pci_config.hpp).

Two threads share a model of the board's address and data pair; no bus is
accessed. The rescue input probe runs against model configuration registers.
The sources are also checked for a second user of the real pair or LoongArch ECAM.
"""
import argparse
import os
import re
import shlex
import subprocess
import tempfile
from pathlib import Path

OWNER = "src/arch/pci_config.cpp"
PAIR = re.compile(r"0x0*(?:cf8|cfc|1be00cf8|1be00cfc|bbe00cf8|bbe00cfc|e000800[04])\b", re.IGNORECASE)


def code(text: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.DOTALL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    users = [str(path.relative_to(root)) for base in ("include", "src") for path in sorted((root / base).rglob("*"))
             if path.suffix in (".cpp", ".hpp", ".h", ".S") and PAIR.search(code(path.read_text()))]
    # The PIIX4 policy names the ports only to refuse a PM block over them.
    users = [name for name in users if name != "include/ok/arch/piix4_pm_poweroff.hpp"]
    if users != [OWNER]:
        raise SystemExit(f"the PCI configuration registers belong to {OWNER} alone: {users}")
    for name in ("src/arch/loongarch64/platform.cpp", "include/ok/driver/qemu_virt/virtio_pci_input.hpp"):
        if re.search(r"0x2000'?0000\b|pcie?_?ecam", code((root / name).read_text()), re.IGNORECASE):
            raise SystemExit(f"{name} must use the PCI configuration service for LoongArch ECAM")
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-pci-config-") as directory:
        probe = Path(directory) / "pci-input"
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                        "-fno-exceptions", "-fno-pie", "-no-pie", *flags,
                        "-DOK_ARCH_TARGET_LOONGARCH64", f"-I{root / 'include'}",
                        str(root / "tests/host/virtio_pci_input_tests.cpp"), "-o", str(probe)], check=True)
        subprocess.run([str(probe)], check=True)
        for test in ("unload", "route", "shutdown"):
            output = Path(directory) / f"pci-{test}"
            subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                            "-fno-exceptions", *flags, "-DOK_ARCH_TARGET_X86_64", f"-I{root / 'include'}", f"-I{root / 'src'}",
                            str(root / f"tests/host/pci_{test}_tests.cpp"), str(root / "src/arch/x86_64/ops.cpp"),
                            "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)
        board = Path(directory) / "pci-platform"
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                        "-fno-exceptions", *flags, "-DOK_ARCH_TARGET_X86_64", f"-I{root / 'include'}", f"-I{root / 'src'}",
                        str(root / "tests/host/pci_platform_tests.cpp"), "-o", str(board)], check=True)
        subprocess.run([str(board)], check=True)
        bus = Path(directory) / "pci-bus"
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                        "-fno-exceptions", *flags, "-DOK_ARCH_TARGET_X86_64", f"-I{root / 'include'}", f"-I{root / 'src'}",
                        str(root / "tests/host/pci_bus_tests.cpp"), str(root / "src/boot/fdt.cpp"),
                        str(root / "src/arch/x86_64/ops.cpp"), "-o", str(bus)], check=True)
        subprocess.run([str(bus)], check=True)
        for debug in ([], ["-DOK_LOCK_DEBUG"]):
            output = Path(directory) / f"pci-config{len(debug)}"
            subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                            "-fno-exceptions", "-pthread", *flags, *debug, "-DOK_ARCH_TARGET_X86_64",
                            f"-I{root / 'include'}", f"-I{root / 'src'}", str(root / "tests/host/pci_config_tests.cpp"),
                            str(root / OWNER), str(root / "src/arch/x86_64/ops.cpp"), "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Build only the in-tree MIT fixture. Emit its boot policy into native read-only data."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess


def build(directory: Path, cc: str, ld: str, arch: str, name: str) -> None:
    root = Path(__file__).resolve().parents[1]
    fixture = root / "tests/fixtures/liblinux"
    directory.mkdir(parents=True, exist_ok=True)
    obj = directory / f"{name}.o"
    elf = directory / f"{name}.elf"
    arm = arch == "aarch64"
    machine = ["-mgeneral-regs-only", "-mno-outline-atomics"] if arm else ["-mno-red-zone"]
    subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                    "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-fvisibility=hidden",
                    *machine, "-fPIC", "-I", str(root / "include"), "-c", str(fixture / f"{name}.c"),
                    "-o", str(obj)], check=True)
    subprocess.run([ld, "-shared", "-s", "--no-undefined", "--build-id=none", "-z", "max-page-size=4096",
                    f"--defsym=LL_TABLE_RESERVED={32 if arm else 0}",
                    "-T", str(fixture / "image.ld"), "-o", str(elf), str(obj)], check=True)
    manifest = struct.pack("<16I", 0x58454c4c, 1, 0, 62, 4096, 1, 6, 0x10421af4, 4, 8, 10000000, 4, 2, 1, 0, 0)
    if name == "net":
        manifest = struct.pack("<16I", 0x58454c4c, 1, 1, 183 if arm else 62, 4096, 2, 0 if arm else 8,
                               1 if arm else 0x10411af4, 0, 8, 10000000, 4, 2, 1, 0, 0)
    image = elf.read_bytes()
    parts = []
    for symbol, data in (("fixture", image), ("manifest", manifest), ("approved_image", hashlib.sha256(image).digest()),
                       ("approved_manifest", hashlib.sha256(manifest).digest())):
        parts.append(f"constexpr u8 {symbol}[] = {{")
        for i in range(0, len(data), 24):
            parts.append(",".join(map(str, data[i:i+24])) + ",")
        parts.append("};")
    output = directory / ("net.inc" if name == "net" else "fixture.inc")
    content = "\n".join(parts) + "\n"
    if not output.exists() or output.read_text() != content:
        output.write_text(content)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("cc")
    parser.add_argument("ld")
    parser.add_argument("arch", choices=("x86_64", "aarch64"), nargs="?", default="x86_64")
    args = parser.parse_args()
    if args.arch == "x86_64":
        build(args.directory, args.cc, args.ld, args.arch, "block")
    build(args.directory, args.cc, args.ld, args.arch, "net")

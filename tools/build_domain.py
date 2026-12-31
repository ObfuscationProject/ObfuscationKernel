#!/usr/bin/env python3
"""Build only the in-tree MIT fixtures. Emit their boot policy into native read-only data.

With --driver a finished driver from elsewhere is approved and embedded in the same way: a network
image, or a package that brings its own manifest.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "tests/fixtures/liblinux"


def manifest(arch: str, name: str) -> bytes:
    if name == "block":
        return struct.pack("<16I", 0x58454c4c, 1, 0, 62, 4096, 1, 6, 0x10421af4, 4, 8, 10000000, 4, 2, 1, 0, 0)
    arm = arch == "aarch64"
    if name == "pci":
        # QEMU's teaching device, any subsystem, any class. Two heap runs.
        return struct.pack("<16I", 0x58454c4c, 1, 4, 183 if arm else 62, 4096, 4, 1, 65536, 32, 0, 10000000, 4, 256,
                           1, 0, 0) + struct.pack("<4I", 0x11e81234, 0xffffffff, 0, 0)
    return struct.pack("<16I", 0x58454c4c, 1, 3, 183 if arm else 62, 4096, 2, 0 if arm else 8,
                       1 if arm else 0x10411af4, 256, 8, 10000000, 4, 64, 1, 0, 0)


def emit(output: Path, image: bytes, description: bytes) -> None:
    parts = []
    for symbol, data in (("fixture", image), ("manifest", description),
                         ("approved_image", hashlib.sha256(image).digest()),
                         ("approved_manifest", hashlib.sha256(description).digest())):
        parts.append(f"constexpr u8 {symbol}[] = {{")
        for i in range(0, len(data), 24):
            parts.append(",".join(map(str, data[i:i+24])) + ",")
        parts.append("};")
    content = "\n".join(parts) + "\n"
    if not output.exists() or output.read_text() != content:
        output.write_text(content)


def package(data: bytes) -> tuple[bytes, bytes]:
    """The image and the manifest of a driver package."""
    services, matches = struct.unpack_from("<2I", data, 20)
    size = 64 + (16 * matches if services & 4 else 0)
    if not 64 < size + 4 <= len(data) or data[size:size + 4] != b"\x7fELF":
        raise ValueError("not a driver package")
    return data[size:], data[:size]


def build(directory: Path, cc: str, ld: str, arch: str, name: str) -> None:
    obj = directory / f"{name}.o"
    elf = directory / f"{name}.elf"
    machine = ["-mgeneral-regs-only", "-mno-outline-atomics"] if arch == "aarch64" else ["-mno-red-zone"]
    # The block fixture has no loads but code. A network image is linked for its fixed place.
    block = name == "block"
    machine += ["-fPIC"] if block else ["-fno-pic", "-fno-pie"]
    link = ["-shared", "-T", str(FIXTURES / "image.ld")] if block else \
        ["-static", "-z", "noexecstack", "-T", str(ROOT / "include/liblinux/program.ld")]
    subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
                    "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-fvisibility=hidden",
                    *machine, "-I", str(ROOT / "include"), "-c", str(FIXTURES / f"{name}.c"),
                    "-o", str(obj)], check=True)
    subprocess.run([ld, "-s", "--no-undefined", "--build-id=none", "-z", "max-page-size=4096", *link,
                    "-o", str(elf), str(obj)], check=True)
    emit(directory / ("fixture.inc" if block else f"{name}.inc"), elf.read_bytes(), manifest(arch, name))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("cc")
    parser.add_argument("ld")
    parser.add_argument("arch", choices=("x86_64", "aarch64"), nargs="?", default="x86_64")
    parser.add_argument("--driver", type=Path, help="a network driver image linked with program.ld, or a package")
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    if args.arch == "x86_64":
        build(args.directory, args.cc, args.ld, args.arch, "block")
    build(args.directory, args.cc, args.ld, args.arch, "net")
    build(args.directory, args.cc, args.ld, args.arch, "pci")
    if args.driver:
        data = args.driver.read_bytes()
        image, description = (data, manifest(args.arch, "net")) if data[:4] == b"\x7fELF" else package(data)
        emit(args.directory / "driver.inc", image, description)

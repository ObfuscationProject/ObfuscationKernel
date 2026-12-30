#!/usr/bin/env python3
"""Join the BIOS sector (src/arch/x86_64/boot16.S) and a kernel payload.

The sector's record at 0x1f0 holds `OKB3`, the largest payload in bytes and the
number of 16 KiB transfers. The number is lowered to what the payload needs, so
the loader reads no padding.
"""
from pathlib import Path
import struct
import sys

RECORD = 0x1F0
MAGIC = b"OKB3"
CHUNK = 32 * 512
CAPACITY = 2048 * CHUNK


def capacity(sector: bytes) -> int:
    """The largest payload this unmodified sector loads."""
    if len(sector) != 512 or sector[-2:] != b"\x55\xaa" or sector[RECORD:RECORD + 4] != MAGIC:
        raise ValueError("BIOS boot sector has no OKB3 record")
    extent, chunks = struct.unpack_from("<IH", sector, RECORD + 4)
    if extent != CAPACITY or chunks * CHUNK != extent:
        raise ValueError("BIOS boot sector does not declare the 32 MiB loader extent")
    return extent


def assemble(sector: bytes, payload: bytes) -> bytes:
    extent = capacity(sector)
    if not 0 < len(payload) <= extent:
        raise ValueError(f"kernel payload is too large or empty: {len(payload)} bytes, limit {extent}")
    chunks = (len(payload) + CHUNK - 1) // CHUNK
    count = struct.pack("<H", chunks)
    return sector[:RECORD + 8] + count + sector[RECORD + 10:] + payload + bytes(chunks * CHUNK - len(payload))


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit("usage: bios_image.py SECTOR PAYLOAD OUT")
    try:
        Path(sys.argv[3]).write_bytes(assemble(Path(sys.argv[1]).read_bytes(), Path(sys.argv[2]).read_bytes()))
    except ValueError as error:
        raise SystemExit(str(error)) from error

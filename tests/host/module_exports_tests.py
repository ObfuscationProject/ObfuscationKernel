"""The SDK exporter's kernel module export-table reader over synthesized ELF images.

Model only: the bytes imitate a linked kernel's .rodata table; the real table
is read from every exported SDK's kernel.elf by tools/export_sdk.py.
"""
from pathlib import Path
import importlib.util
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_exporter():
    spec = importlib.util.spec_from_file_location('module_exports_exporter', ROOT / 'tools/export_sdk.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


EXPORTER = load_exporter()


def synthesize(wide: bool, big: bool, names: list[str], *, begin_label=True, target=0x1000, skew=0) -> bytes:
    """An ELF with .rodata holding {address, name} records and their strings, and the two labels."""
    order = '>' if big else '<'
    word = 'Q' if wide else 'I'
    record = 16 if wide else 8
    base = 0x80000000
    strings = b''.join(name.encode() + b'\0' for name in names)
    table = len(names) * record
    rodata = bytearray(table) + strings
    cursor = table
    for index, name in enumerate(names):
        struct.pack_into(order + word * 2, rodata, index * record, target + index, base + cursor)
        cursor += len(name) + 1
    strtab = b'\0ok_kernel_module_exports_begin\0ok_kernel_module_exports_end\0'
    labels = [(1, base) if begin_label else (1, base + 0x10000), (32, base + table + skew)]
    if wide:
        symtab = bytes(24) + b''.join(struct.pack(order + 'IBBHQQ', name, 0, 0, 1, value, 0) for name, value in labels)
    else:
        symtab = bytes(16) + b''.join(struct.pack(order + 'IIIBBH', name, value, 0, 0, 0, 1) for name, value in labels)
    shstrtab = b'\0.rodata\0.symtab\0.strtab\0.shstrtab\0'
    header = 64 if wide else 52
    offsets = []
    blob = bytearray(header)
    for part in (bytes(rodata), symtab, strtab, shstrtab):
        offsets.append(len(blob))
        blob += part
        blob += bytes(-len(blob) % 8)
    shoff = len(blob)
    entsize = 64 if wide else 40
    sections = [(0, 0, 0, 0, 0, 0, 0, 0), (1, 1, base, offsets[0], len(rodata), 0, 0, 0),
                (9, 2, 0, offsets[1], len(symtab), 3, 1, 24 if wide else 16),
                (17, 3, 0, offsets[2], len(strtab), 0, 0, 0), (25, 3, 0, offsets[3], len(shstrtab), 0, 0, 0)]
    for name, kind, addr, offset, size, link, info, ent in sections:
        if wide:
            blob += struct.pack(order + 'IIQQQQIIQQ', name, kind, 2, addr, offset, size, link, info, 8, ent)
        else:
            blob += struct.pack(order + 'IIIIIIIIII', name, kind, 2, addr, offset, size, link, info, 8, ent)
    ident = b'\x7fELF' + bytes([2 if wide else 1, 2 if big else 1, 1]) + bytes(9)
    blob[:16] = ident
    if wide:
        struct.pack_into(order + 'Q', blob, 40, shoff)
        struct.pack_into(order + 'HHH', blob, 58, entsize, len(sections), 4)
    else:
        struct.pack_into(order + 'I', blob, 32, shoff)
        struct.pack_into(order + 'HHH', blob, 46, entsize, len(sections), 4)
    return bytes(blob)


class ModuleExportTableReader(unittest.TestCase):
    def read(self, data: bytes) -> list[str]:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'kernel.elf'
            path.write_bytes(data)
            return EXPORTER.kernel_module_exports(path)

    def test_every_class_and_byte_order(self):
        names = ['memcpy', '_ZN2ok9interrupt17bind_platform_irqEtNS0_10IrqTriggerEPFvPvtES2_', '_ZdlPv']
        for wide in (False, True):
            for big in (False, True):
                self.assertEqual(self.read(synthesize(wide, big, names)), names, (wide, big))

    def test_refusals(self):
        with self.assertRaisesRegex(ValueError, 'not ELF'):
            self.read(b'not an elf image')
        with self.assertRaisesRegex(ValueError, 'twice'):
            self.read(synthesize(True, False, ['memcpy', 'memcpy']))
        with self.assertRaisesRegex(ValueError, 'empty'):
            self.read(synthesize(True, False, ['memcpy'], target=0))
        with self.assertRaisesRegex(ValueError, 'bounds'):
            self.read(synthesize(False, True, ['memcpy', 'memset'], skew=4))
        with self.assertRaisesRegex(ValueError, 'bounds'):
            self.read(synthesize(True, False, ['memcpy'], begin_label=False))


if __name__ == '__main__':
    unittest.main()

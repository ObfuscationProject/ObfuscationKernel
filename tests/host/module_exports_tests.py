"""The SDK exporter's kernel module export-table reader over synthesized ELF images,
and the module-to-module import contract (module_import_profile okmod-requires-v1):
the readers of a module object's requirement and export-name sections and the
import check a packager applies.

Model only: the bytes imitate a linked kernel's .rodata table and module
objects' sections; the real table is read from every exported SDK's kernel.elf
by tools/export_sdk.py, and scripts/test_module_loader.py reads the real
fixture objects of all ten profiles.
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


def module_object(wide: bool, big: bool, sections: list[tuple[str, int, int, bytes]], kind: int = 1) -> bytes:
    """An ELF relocatable object (e_type `kind`) holding the given (name, type, flags, contents) sections."""
    order = '>' if big else '<'
    names = b'\0' + b''.join(name.encode() + b'\0' for name, *_ in sections) + b'.shstrtab\0'
    header = 64 if wide else 52
    blob = bytearray(header)
    placed = []
    cursor = 1
    for name, kind_, flags, contents in sections:
        placed.append((cursor, kind_, flags, len(blob), len(contents)))
        cursor += len(name) + 1
        blob += contents + bytes(-len(contents) % 8)
    placed.append((cursor, 3, 0, len(blob), len(names)))
    blob += names + bytes(-len(names) % 8)
    shoff = len(blob)
    entsize = 64 if wide else 40
    blob += bytes(entsize)
    for name, kind_, flags, offset, size in placed:
        if wide:
            blob += struct.pack(order + 'IIQQQQIIQQ', name, kind_, flags, 0, offset, size, 0, 0, 1, 0)
        else:
            blob += struct.pack(order + 'IIIIIIIIII', name, kind_, flags, 0, offset, size, 0, 0, 1, 0)
    blob[:16] = b'\x7fELF' + bytes([2 if wide else 1, 2 if big else 1, 1]) + bytes(9)
    struct.pack_into(order + 'H', blob, 16, kind)
    if wide:
        struct.pack_into(order + 'Q', blob, 40, shoff)
        struct.pack_into(order + 'HHH', blob, 58, entsize, len(placed) + 1, len(placed))
    else:
        struct.pack_into(order + 'I', blob, 32, shoff)
        struct.pack_into(order + 'HHH', blob, 46, entsize, len(placed) + 1, len(placed))
    return bytes(blob)


def requires(*names: str, flags: int = 0) -> tuple[str, int, int, bytes]:
    return ('.ok_module_requires', 1, flags, b''.join(name.encode() + b'\0' for name in names))


def export_names(*names: str) -> tuple[str, int, int, bytes]:
    return ('.rodata.ok_module_export_names', 1, 2, b''.join(name.encode() + b'\0' for name in names))


class ModuleImportContract(unittest.TestCase):
    def test_profile_is_in_the_manifest(self):
        self.assertEqual(EXPORTER.NATIVE_MODULE_IMPORT_PROFILE, 'okmod-requires-v1')
        source = (ROOT / 'tools/export_sdk.py').read_text()
        self.assertIn('"module_import_profile": NATIVE_MODULE_IMPORT_PROFILE', source)

    def test_requirements_and_exports_in_every_class_and_byte_order(self):
        for wide in (False, True):
            for big in (False, True):
                data = module_object(wide, big, [('.text', 1, 6, b'\0' * 16), requires('drm-core', 'linux-compat'),
                                                 export_names('drm_dev_alloc', '_ZN2ok4test1fEv')])
                self.assertEqual(EXPORTER.module_requirements(data), ['drm-core', 'linux-compat'], (wide, big))
                self.assertEqual(EXPORTER.module_export_names(data), ['drm_dev_alloc', '_ZN2ok4test1fEv'])
                bare = module_object(wide, big, [('.text', 1, 6, b'\0' * 4)])
                self.assertEqual(EXPORTER.module_requirements(bare), [])
                self.assertEqual(EXPORTER.module_export_names(bare), [])

    def test_requirement_section_refusals(self):
        for sections, pattern in (
                ([requires('a', flags=2)], 'SHF_ALLOC'),
                ([('.ok_module_requires', 8, 0, b'')], 'PROGBITS'),
                ([('.ok_module_requires', 1, 0, b'a')], 'unterminated'),
                ([('.ok_module_requires', 1, 0, b'a\0\0')], 'empty'),
                ([requires('a', 'a')], 'repeated'),
                ([requires('x' * 48)], 'too long'),
                ([requires(*[f'm{i}' for i in range(9)])], 'bound'),
                ([requires('a'), requires('b')], 'two')):
            with self.assertRaisesRegex(ValueError, pattern):
                EXPORTER.module_requirements(module_object(True, False, sections))
        with self.assertRaisesRegex(ValueError, 'not an ELF relocatable'):
            EXPORTER.module_requirements(module_object(True, False, [requires('a')], kind=2))
        with self.assertRaisesRegex(ValueError, 'not ELF'):
            EXPORTER.module_requirements(b'nope')
        with self.assertRaisesRegex(ValueError, 'twice'):
            EXPORTER.module_export_names(module_object(False, True, [export_names('f', 'f')]))

    def test_import_check(self):
        kernel = {'memcpy', 'native_module_allocate'}
        modules = {'linux-compat': {'kmalloc', 'kfree'}, 'drm-core': {'drm_dev_alloc'}, 'other': {'secret'}}
        EXPORTER.check_module_imports('virtio-gpu', {'memcpy', 'kmalloc', 'drm_dev_alloc'}, kernel,
                                      ['linux-compat', 'drm-core'], modules)
        EXPORTER.check_module_imports('linux-compat', {'native_module_allocate'}, kernel, [], modules)
        with self.assertRaisesRegex(ValueError, 'does not require: drm_dev_alloc \\(drm-core\\)'):
            EXPORTER.check_module_imports('virtio-gpu', {'kmalloc', 'drm_dev_alloc'}, kernel, ['linux-compat'], modules)
        with self.assertRaisesRegex(ValueError, 'neither the kernel nor its required modules export: missing'):
            EXPORTER.check_module_imports('virtio-gpu', {'kmalloc', 'missing'}, kernel, ['linux-compat'], modules)
        with self.assertRaisesRegex(ValueError, 'not supplied: absent'):
            EXPORTER.check_module_imports('virtio-gpu', set(), kernel, ['absent'], modules)
        with self.assertRaisesRegex(ValueError, 'requires itself'):
            EXPORTER.check_module_imports('drm-core', set(), kernel, ['drm-core'], modules)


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

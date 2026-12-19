#!/usr/bin/env python3
"""Hosted models of the platform power discovery (scope=model; no register is written).

  test_platform_power.py [--sanitize] [--cxx g++] [--toolchain-root DIR]

boot::parse_acpi_power runs tests/host/acpi_power_tests.cpp over synthetic
ACPI tables. For boot::parse_fdt_power:

Synthetic device trees cover PSCI conduits, syscon power nodes behind a
translated bus, reg-io-width, masks, the Freescale GPIO power-off line and
GUTS, disabled nodes, and the refusals (an unknown phandle, a bus without
ranges, a register outside its bus, a pin outside the block); a refused tree
must leave the output unchanged. With --toolchain-root, the device trees of
the SysToolchain QEMU 10.2 boards the kernel runs on (virt for aarch64,
arm32, rv64, rv32 and loongarch64, ppce500) are dumped with dumpdtb and must
yield the controls src/arch/terminal_power.cpp uses.
"""
import argparse
import os
import shlex
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class Tree:
    """A minimal FDT v17 writer: nodes are (name, [(property, bytes)], [children])."""

    def __init__(self):
        self.strings = bytearray()
        self.offsets = {}

    def name(self, text):
        if text not in self.offsets:
            self.offsets[text] = len(self.strings)
            self.strings += text.encode() + b'\0'
        return self.offsets[text]

    def node(self, out, name, properties, children):
        out += struct.pack('>I', 1) + name.encode() + b'\0'
        out += b'\0' * (-len(out) % 4)
        for key, value in properties:
            out += struct.pack('>III', 3, len(value), self.name(key)) + value
            out += b'\0' * (-len(out) % 4)
        for child in children:
            self.node(out, *child)
        out += struct.pack('>I', 2)

    def build(self, root):
        structure = bytearray()
        self.node(structure, '', *root)
        structure += struct.pack('>I', 9)
        reserve = struct.pack('>QQ', 0, 0)
        header = 40
        off_reserve = header
        off_struct = off_reserve + len(reserve)
        off_strings = off_struct + len(structure)
        total = off_strings + len(self.strings)
        return struct.pack('>10I', 0xd00dfeed, total, off_struct, off_strings, off_reserve, 17, 16, 0,
                           len(self.strings), len(structure)) + reserve + bytes(structure) + bytes(self.strings)


def cells(*values):
    return b''.join(struct.pack('>I', v) for v in values)


def text(*values):
    return b''.join(v.encode() + b'\0' for v in values)


def root(*children, address=2, size=2):
    return ([('#address-cells', cells(address)), ('#size-cells', cells(size)), ('compatible', text('test'))],
            list(children))


CASES = {
    # PSCI 1.0 over SMC; a PSCI 0.1-only node is ignored.
    'psci-smc': (root(('psci', [('compatible', text('arm,psci-1.0', 'arm,psci')), ('method', text('smc'))], [])),
                 'status=ok psci=smc poweroff=none reboot=none gpio=none guts=none'),
    'psci-01': (root(('psci', [('compatible', text('arm,psci')), ('method', text('hvc'))], [])),
                'status=ok psci=none poweroff=none reboot=none gpio=none guts=none'),
    # A syscon behind /soc whose ranges move child 0 to 0x40000000, with a
    # 16-bit register, a mask and an offset.
    'syscon-translated': (root(
        ('soc', [('#address-cells', cells(1)), ('#size-cells', cells(1)),
                 ('ranges', cells(0x0, 0x0, 0x40000000, 0x100000))],
         [('ctl@1000', [('reg', cells(0x1000, 0x100)), ('phandle', cells(7)), ('reg-io-width', cells(2))], [])]),
        ('poweroff', [('compatible', text('syscon-poweroff')), ('regmap', cells(7)), ('offset', cells(4)),
                      ('value', cells(0x30)), ('mask', cells(0xf0))], []),
        ('reboot', [('compatible', text('syscon-reboot')), ('regmap', cells(7)), ('mask', cells(0x1))], [])),
        'status=ok psci=none poweroff=0x40001004:0x30:0xf0:2 reboot=0x40001000:0x1:0x1:2 gpio=none guts=none'),
    # A disabled power node is not a control.
    'syscon-disabled': (root(
        ('test@100000', [('reg', cells(0, 0x100000, 0, 0x1000)), ('phandle', cells(4))], []),
        ('poweroff', [('compatible', text('syscon-poweroff')), ('regmap', cells(4)), ('value', cells(0x5555)),
                      ('status', text('disabled'))], [])),
        'status=ok psci=none poweroff=none reboot=none gpio=none guts=none'),
    'unknown-phandle': (root(
        ('poweroff', [('compatible', text('syscon-poweroff')), ('regmap', cells(9)), ('value', cells(1))], [])),
        'status=FDT phandle does not name a node unchanged=1'),
    'bus-without-ranges': (root(
        ('bus', [('#address-cells', cells(1)), ('#size-cells', cells(1))],
         [('dev@0', [('reg', cells(0, 4)), ('phandle', cells(3))], [])]),
        ('reboot', [('compatible', text('syscon-reboot')), ('regmap', cells(3)), ('value', cells(1))], [])),
        'status=FDT bus without ranges cannot be translated unchanged=1'),
    'outside-ranges': (root(
        ('bus', [('#address-cells', cells(1)), ('#size-cells', cells(1)), ('ranges', cells(0, 0, 0x1000, 0x10))],
         [('dev@100', [('reg', cells(0x100, 4)), ('phandle', cells(3))], [])]),
        ('reboot', [('compatible', text('syscon-reboot')), ('regmap', cells(3)), ('value', cells(1))], [])),
        'status=FDT power register lies outside its bus ranges unchanged=1'),
    # The ppce500 shape: CCSR soc with a 36-bit parent address.
    'e500': (root(
        ('soc@fe0000000', [('#address-cells', cells(1)), ('#size-cells', cells(1)),
                           ('ranges', cells(0, 0xf, 0xe0000000, 0x100000))],
         [('gpio@ff000', [('compatible', text('fsl,qoriq-gpio')), ('reg', cells(0xff000, 0x1000)),
                          ('phandle', cells(5))], []),
          ('power-off', [('compatible', text('gpio-poweroff')), ('gpios', cells(5, 3, 1))], []),
          ('global-utilities@e0000', [('compatible', text('fsl,mpc8544-guts')), ('reg', cells(0xe0000, 0x1000)),
                                      ('fsl,has-rstcr', b'')], [])])),
        'status=ok psci=none poweroff=none reboot=none gpio=0xfe00ff000:3:1 guts=0xfe00e0000'),
    'gpio-pin': (root(
        ('gpio@0', [('compatible', text('fsl,mpc8xxx-gpio')), ('reg', cells(0, 0, 0, 0x100)), ('phandle', cells(5))], []),
        ('power-off', [('compatible', text('gpio-poweroff')), ('gpios', cells(5, 40, 0))], [])),
        'status=FDT gpio-poweroff pin is outside the 32-line block unchanged=1'),
    # GUTS without fsl,has-rstcr does not reset.
    'guts-no-rstcr': (root(('guts@0', [('compatible', text('fsl,p2020-guts')), ('reg', cells(0, 0, 0, 0x1000))], [])),
                      'status=ok psci=none poweroff=none reboot=none gpio=none guts=none'),
}

BOARDS = {
    'aarch64': ('aarch64-elf', 'qemu-system-aarch64', ['-M', 'virt', '-cpu', 'cortex-a57', '-m', '512M'],
                'psci=hvc poweroff=none reboot=none gpio=none guts=none'),
    'arm32': ('arm-none-eabi', 'qemu-system-arm', ['-M', 'virt', '-cpu', 'cortex-a15', '-m', '512M'],
              'psci=hvc poweroff=none reboot=none gpio=none guts=none'),
    'rv64': ('riscv64-elf', 'qemu-system-riscv64', ['-M', 'virt', '-m', '512M', '-bios', 'none'],
             'psci=none poweroff=0x100000:0x5555:0xffffffff:4 reboot=0x100000:0x7777:0xffffffff:4 gpio=none guts=none'),
    'rv32': ('riscv32-elf', 'qemu-system-riscv32', ['-M', 'virt', '-m', '512M', '-bios', 'none'],
             'psci=none poweroff=0x100000:0x5555:0xffffffff:4 reboot=0x100000:0x7777:0xffffffff:4 gpio=none guts=none'),
    'loongarch64': ('loongarch64-elf', 'qemu-system-loongarch64', ['-M', 'virt', '-m', '2G'],
                    'psci=none poweroff=0x100e001c:0x34:0xffffffff:1 reboot=0x100e001e:0x42:0xffffffff:1 gpio=none '
                    'guts=none'),
    'ppc': ('powerpc-eabi', 'qemu-system-ppc', ['-M', 'ppce500', '-cpu', 'e500v2', '-m', '512M'],
            'psci=none poweroff=none reboot=none gpio=0xfe00ff000:0:0 guts=0xfe00e0000'),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--toolchain-root', type=Path, help='SysToolchain tree with <triple>/bin/qemu-system-*')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ok-platform-power-') as name:
        work = Path(name)
        binary = work / 'fdt-power'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1' if args.sanitize else '-O2', '-g', '-Wall',
                        '-Wextra', '-Wpedantic', '-Werror',
                        *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []),
                        '-I', str(ROOT / 'include'), str(ROOT / 'tests/host/fdt_power_tests.cpp'),
                        str(ROOT / 'src/boot/fdt.cpp'), '-o', str(binary)], check=True)
        files, expected = [], {}
        for case, (tree, want) in CASES.items():
            path = work / f'{case}.dtb'
            path.write_bytes(Tree().build(tree))
            files.append(str(path))
            expected[str(path)] = want
        if args.toolchain_root:
            for board, (triple, qemu, machine, want) in BOARDS.items():
                path = work / f'board-{board}.dtb'
                dump = machine[:]
                dump[1] += f',dumpdtb={path}'
                subprocess.run([str(args.toolchain_root / triple / 'bin' / qemu), *dump, '-display', 'none'],
                               check=True, capture_output=True)
                files.append(str(path))
                expected[str(path)] = 'status=ok ' + want
        acpi = work / 'acpi-power'
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1' if args.sanitize else '-O2', '-g', '-Wall',
                        '-Wextra', '-Wpedantic', '-Werror',
                        *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []),
                        '-I', str(ROOT / 'include'), str(ROOT / 'tests/host/acpi_power_tests.cpp'),
                        str(ROOT / 'src/boot/acpi_madt.cpp'), '-o', str(acpi)], check=True)
        print(subprocess.run([str(acpi)], check=True, capture_output=True, text=True).stdout, end='')
        output = subprocess.run([str(binary), *files], check=True, capture_output=True, text=True).stdout
        seen = dict(line.split(' ', 1) for line in output.splitlines())
        failures = [f'{Path(path).name}: {seen.get(path)!r} != {want!r}' for path, want in expected.items()
                    if seen.get(path) != want]
        if failures:
            raise SystemExit('FAIL\n' + '\n'.join(failures))
    boards = f', {len(BOARDS)} QEMU board trees' if args.toolchain_root else ''
    print(f'PASS hosted FDT power controls: {len(CASES)} synthetic trees{boards}; no register written')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Hosted models of the platform power discovery (scope=model; no register is written).

  test_platform_power.py [--sanitize] [--cxx g++] [--toolchain-root DIR]

boot::parse_acpi_power runs tests/host/acpi_power_tests.cpp over synthetic
ACPI tables. For boot::parse_fdt_power:

Synthetic device trees cover PSCI conduits, syscon power nodes behind a
translated bus, reg-io-width, masks, the Freescale GPIO power-off line and
GUTS, LS7A and ppce500 RTC mappings, disabled nodes, and the refusals (an unknown phandle, a bus without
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
        'status=FDT register lies outside its bus ranges unchanged=1'),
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


def toy(*, address=0x100d0100, size=0x100, high=0, status='okay'):
    return (f'rtc@{address:x}', [('compatible', text('vendor,revision', 'loongson,ls7a-rtc')),
                                ('reg', cells(high, address, 0, size)), ('status', text(status))], [])


def e500_rtc(*, offset=0x3000, size=0x14, slave=0x68, controller='fsl-i2c', status='okay',
             ranges=(0, 0xf, 0xe0000000, 0x100000), slave_status='okay', address_cells=1):
    rtc = (f'rtc@{slave:x}', [('compatible', text('pericom,pt7c4338')), ('reg', cells(slave)),
                             ('status', text(slave_status))], [])
    i2c = (f'i2c@{offset:x}', [('compatible', text(controller)), ('reg', cells(offset, size)),
                              ('#address-cells', cells(address_cells)), ('#size-cells', cells(0))], [rtc])
    return ('soc', [('#address-cells', cells(1)), ('#size-cells', cells(1)),
                    ('ranges', cells(*ranges)), ('status', text(status))], [i2c])


NO_POWER = 'status=ok psci=none poweroff=none reboot=none gpio=none guts=none'
CASES.update({
    'toy': (root(toy()), NO_POWER + ' ls7a=0x100d0100'),
    'toy-moved': (root(toy(address=0x100d0200)), NO_POWER + ' ls7a=0x100d0200'),
    'toy-disabled': (root(toy(status='disabled')), NO_POWER),
    'toy-duplicate': (root(toy(), toy(address=0x100d0200)), NO_POWER),
    'toy-short': (root(toy(size=0x43)), NO_POWER),
    'toy-unaligned': (root(toy(address=0x100d0101)), NO_POWER),
    'toy-ram': (root(toy(address=0x90000000)), NO_POWER),
    'toy-straddles-ram': (root(toy(address=0x7fffff80)), NO_POWER),
    'toy-high': (root(toy(high=1)), NO_POWER),
    'toy-wrap': (root(toy(high=0xffffffff, address=0xffffffc0)), NO_POWER),
    'toy-truncated': (root(('rtc', [('compatible', text('loongson,ls7a-rtc')),
                                    ('reg', cells(0, 0x100d0100))], [])), NO_POWER),
    'ds1338': (root(e500_rtc()), NO_POWER + ' ds1338=0xe0003000'),
    'ds1338-moved': (root(e500_rtc(offset=0x5100, ranges=(0x1000, 0xf, 0xe0000200, 0x10000))),
                     NO_POWER + ' ds1338=0xe0004300'),
    'ds1338-disabled': (root(e500_rtc(slave_status='disabled')), NO_POWER),
    'ds1338-disabled-soc': (root(e500_rtc(status='disabled')), NO_POWER),
    'ds1338-parent': (root(e500_rtc(controller='other')), NO_POWER),
    'ds1338-slave': (root(e500_rtc(slave=0x69)), NO_POWER),
    'ds1338-cells': (root(e500_rtc(address_cells=2)), NO_POWER),
    'ds1338-short': (root(e500_rtc(size=0x10)), NO_POWER),
    'ds1338-outside-ccsr': (root(e500_rtc(ranges=(0, 0, 0xe0000000, 0x100000))), NO_POWER),
    'ds1338-straddles-ccsr': (root(e500_rtc(offset=0xffff0, ranges=(0, 0xf, 0xe0000000, 0x200000))), NO_POWER),
    'ds1338-overlong': (root(e500_rtc(offset=0xfff00, size=0x200, ranges=(0, 0xf, 0xe0000000, 0x200000))), NO_POWER),
    'ds1338-straddles-range': (root(e500_rtc(ranges=(0, 0xf, 0xe0000000, 0x3010))), NO_POWER),
    'ds1338-bad-range': (root(e500_rtc(ranges=(0, 0xf, 0xe0000000))), NO_POWER),
    'ds1338-wrap': (root(e500_rtc(ranges=(0, 0xffffffff, 0xfffff000, 0x10000))), NO_POWER),
})

CCSR = (0, 0xf, 0xe0000000, 0x10000)
for name, window in {
    'full': (0, 0xf, 0xe0001000, 0x10000),
    'first-byte': (0x2fff, 0xf, 0xe0001000, 2),
    'last-byte': (0x3013, 0xf, 0xe0005000, 8),
    'interior': (0x3008, 0xf, 0xe0001000, 1),
}.items():
    for order, ranges in enumerate((CCSR + window, window + CCSR)):
        CASES[f'ds1338-conflict-{name}-{order}'] = (root(e500_rtc(ranges=ranges)), NO_POWER)

CASES.update({
    'ds1338-consistent': (root(e500_rtc(ranges=(0x3008, 0xf, 0xe0003008, 1) + CCSR + CCSR)),
                          NO_POWER + ' ds1338=0xe0003000'),
    'ds1338-adjacent': (root(e500_rtc(ranges=CCSR + (0x3014, 0xf, 0xe0001000, 1))),
                        NO_POWER + ' ds1338=0xe0003000'),
    'ds1338-split': (root(e500_rtc(ranges=(0, 0xf, 0xe0000000, 0x3010, 0x3010, 0xf, 0xe0003010, 4))), NO_POWER),
    'toy-conflict': (root(('bus', [('#address-cells', cells(2)), ('#size-cells', cells(2)),
                                   ('ranges', cells(0, 0, 0, 0, 0, 0x20000000,
                                                    0, 0x100d01ff, 0, 0x100d0000, 0, 1))], [toy()])), NO_POWER),
})


def bus(child, ranges, address=1, size=1):
    return ('bus', [('#address-cells', cells(address)), ('#size-cells', cells(size)),
                    ('ranges', cells(*ranges))], [child])


def ls7a(*reg):
    return ('rtc', [('compatible', text('loongson,ls7a-rtc')), ('reg', cells(*reg))], [])


def narrow_identity(high, low):
    # A wider outer bus could otherwise translate the out-of-bounds address.
    inner = bus(ls7a(high, low, 0x100), (), address=2)
    return root(bus(bus(inner, ()), (high, low, 0, 0x100d0100, 0x100), address=2))


TOY = NO_POWER + ' ls7a=0x100d0100'
CASES.update({
    'ds1338-reg-wrap32': (root(e500_rtc(offset=0xfffffff0, ranges=(0xfffffff0, 0xf, 0xe0003000, 0x100))), NO_POWER),
    'ds1338-child-wrap32': (root(e500_rtc(offset=0xffffff00, ranges=(0xffffff00, 0xf, 0xe0003000, 0x101))), NO_POWER),
    'ds1338-child-end32': (root(e500_rtc(offset=0xffffffec, ranges=(0xffffffec, 0xf, 0xe0003000, 0x14))),
                           NO_POWER + ' ds1338=0xe0003000'),
    'toy-two-size-cells': (root(bus(ls7a(0, 0, 0x100), (0, 0, 0x100d0100, 1, 1), size=2)), NO_POWER),
    'toy-end64': (root(bus(ls7a(0xffffffff, 0xffffff00, 0x100),
                           (0xffffffff, 0xffffff00, 0, 0x100d0100, 0x100), address=2)), TOY),
    'toy-parent-wrap32': (root(bus(bus(ls7a(0, 0x100), (0, 0xffffff00, 0x101)),
                                   (0xffffff00, 0, 0x100d0100, 0x100))), NO_POWER),
    'toy-parent-end32': (root(bus(bus(ls7a(0, 0x100), (0, 0xffffff00, 0x100)),
                                  (0xffffff00, 0, 0x100d0100, 0x100))), TOY),
    'toy-identity-narrow': (narrow_identity(1, 0), NO_POWER),
    'toy-identity-wrap32': (narrow_identity(0, 0xffffff01), NO_POWER),
    'toy-identity-end32': (narrow_identity(0, 0xffffff00), TOY),
})


def peer(*reg, status='okay'):
    return ('other', [('reg', cells(*reg)), ('status', text(status))], [])


serial = peer(0x4500, 0x100)
soc = e500_rtc(offset=0x44f8)
soc[2].append(serial)
family = toy()
family[1].extend([('#address-cells', cells(1)), ('#size-cells', cells(1)), ('ranges', b'')])
family[2].append(bus(peer(0x100d0100, 4), ()))
container = bus(family, (), address=2, size=2)
container[1].append(('reg', cells(0, 0x100d0000, 0, 0x1000)))
disabled = bus(peer(0, 1), (0, 0, 0x100d0100, 1))
disabled[1].append(('status', text('disabled')))
CASES.update({
    'ds1338-serial': (root(soc), NO_POWER),
    'ds1338-root-peer': (root(peer(0xf, 0xe0003013, 0, 1), e500_rtc()), NO_POWER),
    'ds1338-adjacent-peer': (root(e500_rtc(), peer(0xf, 0xe0003014, 0, 1)), NO_POWER + ' ds1338=0xe0003000'),
    'toy-peer-first-byte': (root(peer(0, 0x100d00ff, 0, 2), toy()), NO_POWER),
    'toy-peer-second-block': (root(toy(), peer(0, 0x100d0000, 0, 4, 0, 0x100d01ff, 0, 1)), NO_POWER),
    'toy-peer-other-bus': (root(toy(), bus(peer(0x20, 4), (0, 0, 0x100d0100, 0x100))), NO_POWER),
    'toy-peer-disabled': (root(toy(), peer(0, 0x100d0108, 0, 4, status='disabled'), disabled), TOY),
    'toy-peer-unmapped': (root(toy(), bus(peer(0x100d0100, 4), (0, 0, 0, 4))), TOY),
    'toy-family': (root(container), TOY),
})


def power_case(device, expected, **widths):
    off = ('poweroff', [('compatible', text('syscon-poweroff')), ('regmap', cells(7)), ('value', cells(1))], [])
    return (root(device, off, **widths),
            f'status=ok psci=none poweroff={expected:#x}:0x1:0xffffffff:4 reboot=none gpio=none guts=none')


def syscon(*reg):
    return ('syscon', [('reg', cells(*reg)), ('phandle', cells(7))], [])


CASES.update({
    'power-last-child-byte': power_case(bus(syscon(0xffffffff, 0xfffff000, 4),
                                            (0xffffffff, 0xfffff000, 0, 0x100000, 0x1000), address=2), 0x100000),
    'power-last-parent-byte': power_case(bus(syscon(0x10, 4), (0, 0xffffffff, 0xfffff000, 0x1000)),
                                         0xfffffffffffff010),
    'power-first-match': power_case(bus(syscon(4), (0, 0, 0x1000, 8, 0, 0, 0x2000, 8)), 0x1004),
    'power-address-only': power_case(bus(syscon(0xffffffff, 0x100), (0xfffffffe, 0, 0x1000, 8)), 0x1001),
    'power-window-past-top': power_case(bus(syscon(4), (0, 0xffffffff, 0xfffffff0, 0x100)), 0xfffffffffffffff4),
    'power-identity-unused-widths': power_case(bus(syscon(0x4000), (), size=3), 0x4000, address=3),
    'power-narrow-identity': power_case(bus(syscon(1, 4), (), address=2), 0x100000004, address=1),
})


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
                    'guts=none ls7a=0x100d0100'),
    'ppc': ('powerpc-eabi', 'qemu-system-ppc', ['-M', 'ppce500', '-cpu', 'e500v2', '-m', '512M'],
            'psci=none poweroff=none reboot=none gpio=0xfe00ff000:0:0 guts=0xfe00e0000 ds1338=0xe0003000'),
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
        subprocess.run([str(binary)], check=True)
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
    print(f'PASS hosted FDT power controls and clocks: {len(CASES)} synthetic trees{boards}; no register written')


if __name__ == '__main__':
    main()

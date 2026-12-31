#!/usr/bin/env python3
"""Check the native module ELF engine against GNU ld on all ten profiles.

Host model only: no module code executes here (the debug kernel's
module-loader test point does that in QEMU guests). Per profile this compiles
the fixture modules tests/kernel/modules/{provider,consumer,memory,mappings,tasks,files}.cpp (and
the consumer without its requirement) with the profile's cross compiler and
the SDK module flags, relocates each with the
host-built engine (tests/host/module_loader_tests.cpp) at a chosen base with
chosen import addresses, links the same object with that toolchain's ld at
the same section addresses, and requires byte-identical sections. A second
placement with far imports must route branches through stubs that decode to
the import addresses on the profiles that have stubs. The module-to-module
import contract (tools/export_sdk.py, module_import_profile) is read from the
same objects: the consumer requires the provider and its provider imports are
the provider's exports; the undeclared variant's are refused.
"""
from __future__ import annotations

import argparse
import json
import re
import shlex
import struct
import subprocess
import sys
import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TRIPLES = {'i386': 'i386-elf', 'x86_64': 'x86_64-elf', 'aarch64': 'aarch64-elf', 'arm32': 'arm-none-eabi',
           'rv64': 'riscv64-elf', 'rv32': 'riscv32-elf', 'loongarch64': 'loongarch64-elf',
           'mips': 'mips-elf', 'mips64': 'mips64-elf', 'ppc': 'powerpc-eabi'}
DEFINES = {'i386': 'I386', 'x86_64': 'X86_64', 'aarch64': 'AARCH64', 'arm32': 'ARM32', 'rv64': 'RV64',
           'rv32': 'RV32', 'loongarch64': 'LOONGARCH64', 'mips': 'MIPS', 'mips64': 'MIPS64', 'ppc': 'PPC'}
# Module placement near each profile's kernel; "far" import offsets exceed the
# direct branch range of the profiles with stubs.
BASES = {'i386': 0x00400000, 'x86_64': 0xffffffff80400000, 'aarch64': 0x40400000, 'arm32': 0x40400000,
         'rv64': 0x80400000, 'rv32': 0x80400000, 'loongarch64': 0x90400000, 'mips': 0x80400000,
         'mips64': 0xffffffff80400000, 'ppc': 0x01400000}
FAR = {'x86_64': -0x200000000, 'aarch64': 0x10000000, 'arm32': 0x10000000, 'loongarch64': 0x10000000,
       'mips': 0x10000000, 'mips64': 0x10000000, 'ppc': 0x10000000}
# Imported kernel state (OK_KERNEL_STATE objects) the fixtures reference as data.
KERNEL_STATE = {'_ZN2ok3smp12spin_serviceE'}
STUB_BYTES = {'x86_64': 16, 'aarch64': 16, 'arm32': 8, 'loongarch64': 20, 'mips': 16, 'mips64': 16, 'ppc': 16}
LD_FLAGS = {'rv64': ['--no-relax'], 'rv32': ['--no-relax'], 'loongarch64': ['--no-relax']}
KERNEL_FLAGS = ['-std=c++23', '-ffreestanding', '-fno-exceptions', '-fno-stack-protector', '-fno-use-cxa-atexit',
                '-fno-threadsafe-statics', '-frtti', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Werror']
# (name, source, extra flags): the debug kernel's embedded fixtures (xmake.lua).
FIXTURES = (('provider', 'provider.cpp', []), ('consumer', 'consumer.cpp', []),
            ('undeclared', 'consumer.cpp', ['-DOK_MODULE_FIXTURE_UNDECLARED']), ('memory', 'memory.cpp', []),
            ('mappings', 'mappings.cpp', []), ('tasks', 'tasks.cpp', []), ('files', 'files.cpp', []))


def load_exporter():
    spec = importlib.util.spec_from_file_location('module_loader_exporter', ROOT / 'tools/export_sdk.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def import_contract(work: Path, imports: dict[str, list[str]]) -> tuple[dict, list]:
    """The import contract over one profile's fixture objects."""
    exporter = load_exporter()
    objects = {name: (work / f'{name}.okmod').read_bytes() for name, _, _ in FIXTURES}
    provided = exporter.module_export_names(objects['provider'])
    requirements = {name: exporter.module_requirements(data) for name, data in objects.items()}
    problems = []
    if requirements != {'provider': [], 'consumer': ['ok-fixture-provider'], 'undeclared': [], 'memory': [],
                        'mappings': [], 'tasks': [], 'files': []}:
        problems.append({'requirements': requirements})
    if len(provided) != 3:
        problems.append({'provider_exports': provided})
    modules = {'ok-fixture-provider': set(provided)}
    consumer = set(imports['consumer'])
    kernel = consumer - set(provided)  # The rest of the consumer's imports are kernel exports.
    try:
        exporter.check_module_imports('ok-fixture-consumer', consumer, kernel, requirements['consumer'], modules)
    except ValueError as error:
        problems.append({'consumer': str(error)})
    try:
        exporter.check_module_imports('ok-fixture-undeclared', set(imports['undeclared']), kernel,
                                      requirements['undeclared'], modules)
        problems.append({'undeclared': 'accepted'})
    except ValueError as error:
        if 'does not require' not in str(error):
            problems.append({'undeclared': str(error)})
    if not consumer & set(provided):
        problems.append({'consumer_imports': sorted(consumer)})
    return {'requirements': requirements['consumer'], 'provider_exports': len(provided)}, problems


def lua_list(text: str) -> list[str]:
    return re.findall(r'"([^"]*)"', text)


def arch_flags() -> tuple[list[str], dict[str, list[str]], dict[str, list[str]]]:
    """The shared module flags, each profile's freestanding plus module flags and its `ld -r` flags (xmake/arch.lua)."""
    source = (ROOT / 'xmake/arch.lua').read_text()
    shared = lua_list(re.search(r'^OK_MODULE_CXXFLAGS = \{([^}]*)\}', source, re.M).group(1))
    profiles: dict[str, list[str]] = {}
    linking: dict[str, list[str]] = {}
    for arch in TRIPLES:
        block = re.search(r'^    %s = \{(.*?)^    \},' % arch, source, re.M | re.S).group(1)
        flags: list[str] = []
        for key in ('freestanding_cxxflags', 'module_cxxflags'):
            found = re.search(r'%s = \{([^}]*)\}' % key, block)
            flags += lua_list(found.group(1)) if found else []
        profiles[arch] = flags
        found = re.search(r'module_ldflags = \{([^}]*)\}', block)
        linking[arch] = lua_list(found.group(1)) if found else []
    return shared, profiles, linking


class Elf:
    """Section reader for the reference link: names, addresses, types and bytes."""

    def __init__(self, path: Path):
        self.data = path.read_bytes()
        if self.data[:4] != b'\x7fELF':
            raise ValueError(f'{path} is not ELF')
        self.wide = self.data[4] == 2
        self.order = '<' if self.data[5] == 1 else '>'
        if self.wide:
            shoff, = struct.unpack_from(self.order + 'Q', self.data, 40)
            shentsize, shnum, shstrndx = struct.unpack_from(self.order + 'HHH', self.data, 58)
        else:
            shoff, = struct.unpack_from(self.order + 'I', self.data, 32)
            shentsize, shnum, shstrndx = struct.unpack_from(self.order + 'HHH', self.data, 46)
        self.sections = []
        for index in range(shnum):
            at = shoff + index * shentsize
            if self.wide:
                name, kind, flags, addr, offset, size = struct.unpack_from(self.order + 'IIQQQQ', self.data, at)
            else:
                name, kind, flags, addr, offset, size = struct.unpack_from(self.order + 'IIIIII', self.data, at)
            self.sections.append([name, kind, addr, offset, size, flags])
        names = self.sections[shstrndx]
        for section in self.sections:
            end = self.data.index(b'\0', names[3] + section[0])
            section[0] = self.data[names[3] + section[0]:end].decode()

    def find(self, name: str):
        found = [s for s in self.sections if s[0] == name]
        return found[0] if len(found) == 1 else None


def undefined_symbols(nm: Path, obj: Path) -> list[str]:
    out = subprocess.run([str(nm), '-u', str(obj)], check=True, capture_output=True, text=True).stdout
    return sorted({line.split()[-1] for line in out.splitlines() if line.strip()})


def got_pc_sites(objdump: Path, obj: Path) -> dict[str, list[tuple[int, str]]]:
    """Per section, the offsets of R_LARCH_GOT_PC_HI20 sites (pcalau12i; the ld.d follows) and their symbols."""
    sites: dict[str, list[tuple[int, str]]] = {}
    section = None
    for line in subprocess.run([str(objdump), '-r', str(obj)], check=True, capture_output=True, text=True).stdout.splitlines():
        if line.startswith('RELOCATION RECORDS FOR ['):
            section = line[len('RELOCATION RECORDS FOR ['):].split(']')[0]
            continue
        fields = line.split()
        if section and len(fields) == 3 and fields[1] == 'R_LARCH_GOT_PC_HI20':
            sites.setdefault(section, []).append((int(fields[0], 16), fields[2]))
    return sites


def got_site_loads(image: bytes, base: int, section_offset: int, site: int, expected: int) -> bool:
    """Whether the pcalau12i/ld.d pair at `site` reads a slot of the image that holds `expected`."""
    hi = int.from_bytes(image[section_offset + site:section_offset + site + 4], 'little')
    lo = int.from_bytes(image[section_offset + site + 4:section_offset + site + 8], 'little')
    if hi >> 25 != 0b0001101 or (lo >> 22) & 0x3ff != 0b0010100011:  # pcalau12i, ld.d
        return False
    si20 = (hi >> 5) & 0xfffff
    si12 = (lo >> 10) & 0xfff
    pc = base + section_offset + site
    slot = (pc & ~0xfff) + ((si20 - (1 << 20) if si20 & (1 << 19) else si20) << 12) + \
        (si12 - (1 << 12) if si12 & (1 << 11) else si12)
    at = slot - base
    return 0 <= at <= len(image) - 8 and int.from_bytes(image[at:at + 8], 'little') == expected


def read_layout(path: Path) -> tuple[dict, list[tuple[int, int, int, str]]]:
    lines = path.read_text().splitlines()
    head = lines[0].split()
    summary = {head[i]: int(head[i + 1]) for i in range(0, len(head), 2)}
    sections = []
    for line in lines[1:]:
        _, index, offset, size, name = line.split(' ', 4)
        sections.append((int(index), int(offset), int(size), name))
    return summary, sections


def decode_stub(arch: str, stub: bytes) -> int:
    if arch == 'x86_64':
        return struct.unpack_from('<Q', stub, 6)[0]
    if arch == 'aarch64':
        return struct.unpack_from('<Q', stub, 8)[0]
    if arch == 'arm32':
        return struct.unpack_from('<I', stub, 4)[0]
    if arch in ('mips', 'mips64', 'ppc'):
        hi, lo = struct.unpack_from('>I', stub, 0)[0] & 0xffff, struct.unpack_from('>I', stub, 4)[0] & 0xffff
        value = ((hi << 16) + (lo - 0x10000 if lo & 0x8000 else lo)) & 0xffffffff
        return value | 0xffffffff00000000 if arch == 'mips64' and value & 0x80000000 else value
    if arch == 'loongarch64':
        words = struct.unpack_from('<5I', stub, 0)
        value = ((words[0] >> 5) & 0xfffff) << 12 | ((words[1] >> 10) & 0xfff)
        value |= ((words[2] >> 5) & 0xfffff) << 32 | ((words[3] >> 10) & 0xfff) << 52
        return value
    raise ValueError(arch)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--toolchain-root', type=Path, required=True)
    parser.add_argument('--cxx', default='g++')
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--arch', action='append', choices=sorted(TRIPLES))
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    report: dict = {'scope': 'model: host relocation engine against GNU ld; no module code executes', 'profiles': {}}
    tool = out / 'module_loader_tests'
    sanitize = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []
    subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
                    '-fno-exceptions', *sanitize, f'-I{ROOT / "include"}',
                    str(ROOT / 'tests/host/module_loader_tests.cpp'), '-o', str(tool)], check=True)
    subprocess.run([str(tool), 'constants'], check=True)
    shared, profiles, linking = arch_flags()
    failures = 0
    for arch in args.arch or list(TRIPLES):
        triple = TRIPLES[arch]
        bindir = args.toolchain_root / triple / 'bin'
        work = out / arch
        work.mkdir()
        row = report['profiles'].setdefault(arch, {'fixtures': {}})
        base = BASES[arch]
        fixture_imports = {}
        for name, source, extra in FIXTURES:
            obj, module = work / f'{name}.o', work / f'{name}.okmod'
            subprocess.run([str(bindir / f'{triple}-g++'), *KERNEL_FLAGS, *profiles[arch], *shared, *extra,
                            f'-DOK_ARCH_TARGET_{DEFINES[arch]}', '-DOK_KERNEL_FREESTANDING',
                            f'-I{ROOT / "include"}', '-c', str(ROOT / 'tests/kernel/modules' / source),
                            '-o', str(obj)], check=True)
            subprocess.run([str(bindir / f'{triple}-ld'), '-r', *linking[arch], '-o', str(module), str(obj)],
                           check=True)
            imports = undefined_symbols(bindir / f'{triple}-nm', module)
            fixture_imports[name] = imports
            near = {symbol: base + 0x100000 + 0x40 * i for i, symbol in enumerate(imports)}
            image, layout = work / f'{name}.image', work / f'{name}.layout'
            subprocess.run([str(tool), 'relocate', arch, str(module), hex(base), str(image), str(layout),
                            *[f'{s}={hex(a)}' for s, a in near.items()]], check=True)
            summary, sections = read_layout(layout)
            names = [s[3] for s in sections]
            script = ['SECTIONS', '{']
            for _index, offset, _size, section in sections:
                if names.count(section) == 1:
                    script.append(f'  {section} {hex(base + offset)} : {{ *({section}) }}')
            # Imports as section-relative symbols: some ports (LoongArch)
            # refuse PC-relative branches to absolute --defsym symbols.
            assignments = ' '.join(f'{symbol} = .; . += 0x40;' for symbol in near)
            script.append(f'  .ok_imports {hex(base + 0x100000)} (NOLOAD) : {{ {assignments} }}')
            script += ['  /DISCARD/ : { *(.comment) *(.note.GNU-stack) }', '}']
            (work / f'{name}.ld').write_text('\n'.join(script) + '\n')
            reference = work / f'{name}.reference.elf'
            # ld merges SHF_MERGE string sections; the loader copies sections
            # verbatim. Clear the merge flags on the copy ld links so both
            # place identical bytes and only relocation results can differ.
            unmerged = work / f'{name}.unmerged.okmod'
            merge_flags = [f'--set-section-flags={section[0]}=alloc,load,readonly,data,contents'
                           for section in Elf(module).sections if section[5] & 0x10 and section[5] & 0x2]
            subprocess.run([str(bindir / f'{triple}-objcopy'), *merge_flags, str(module), str(unmerged)], check=True)
            subprocess.run([str(bindir / f'{triple}-ld'), '-static', '-nostdlib', '--no-check-sections', '-e', '0',
                            *LD_FLAGS.get(arch, []), *linking[arch], '-T', str(work / f'{name}.ld'),
                            '-o', str(reference), str(unmerged)], check=True)
            elf = Elf(reference)
            ours = image.read_bytes()
            compared, mismatches, skipped = 0, [], []
            got_sites = got_pc_sites(bindir / f'{triple}-objdump', module) if arch == 'loongarch64' else {}
            for _index, offset, size, section in sections:
                found = elf.find(section) if names.count(section) == 1 else None
                if found is None:
                    skipped.append(section)
                    continue
                if found[1] == 8:  # NOBITS
                    continue
                theirs = bytearray(elf.data[found[3]:found[3] + found[4]])
                mine = bytearray(ours[offset:offset + size])
                # GOT-indirect sites (LoongArch external data): ld and the
                # loader place the GOT differently, so those instruction words
                # differ by design; each pair must instead load, from the
                # loader's own slot, the import's address.
                for site, symbol in got_sites.get(section, []):
                    if not got_site_loads(ours, base, offset, site, near[symbol]):
                        mismatches.append({'section': section, 'got_site': site, 'symbol': symbol})
                    for at in (site, site + 4):
                        theirs[at:at + 4] = mine[at:at + 4] = b'\0' * 4
                if found[2] != base + offset or theirs != mine:
                    first = next((i for i in range(min(len(theirs), len(mine))) if theirs[i] != mine[i]), None)
                    mismatches.append({'section': section, 'address': hex(found[2]), 'first_difference': first})
                compared += size
            far_row = None
            if arch in FAR:
                # Code imports go far; kernel state a module reads as data
                # (ok/core/kernel_state.hpp) stays within the profile's data
                # reach, as the kernel keeps it next to module memory.
                far = {symbol: (near[symbol] if symbol in KERNEL_STATE else base + FAR[arch] + 0x40 * i)
                       for i, symbol in enumerate(imports)}
                far_image, far_layout = work / f'{name}.far.image', work / f'{name}.far.layout'
                subprocess.run([str(tool), 'relocate', arch, str(module), hex(base), str(far_image), str(far_layout),
                                *[f'{s}={hex(a)}' for s, a in far.items()]], check=True)
                far_summary, _ = read_layout(far_layout)
                data = far_image.read_bytes()
                targets = [decode_stub(arch, data[far_summary['stub_offset'] + i * STUB_BYTES[arch]:][:24])
                           for i in range(far_summary['stubs'])]
                far_row = {'stubs': far_summary['stubs'], 'stub_targets_are_imports':
                           all(t in far.values() for t in targets)}
                if far_summary['stubs'] == 0 or not far_row['stub_targets_are_imports']:
                    mismatches.append({'far_stubs': far_row})
            row['fixtures'][name] = {'relocations': summary['applied'], 'imports': len(imports),
                                     'sections': len(sections), 'bytes_compared': compared,
                                     'skipped_sections': skipped, 'mismatches': mismatches, 'far': far_row}
            status = 'pass' if not mismatches and compared else 'FAIL'
            failures += status != 'pass'
            print(f'{arch} {name}: relocations={summary["applied"]} imports={len(imports)} '
                  f'bytes_compared={compared} skipped={len(skipped)} '
                  f'far_stubs={far_row["stubs"] if far_row else "n/a"} {status}', flush=True)
        contract, problems = import_contract(work, fixture_imports)
        row['import_contract'] = {**contract, 'problems': problems}
        failures += bool(problems)
        print(f'{arch} import contract: requires={contract["requirements"]} '
              f'provider_exports={contract["provider_exports"]} {"FAIL " + str(problems) if problems else "pass"}',
              flush=True)
    report['failures'] = failures
    (out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'module loader model: {"pass" if failures == 0 else "FAIL"} ({failures} failures)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())

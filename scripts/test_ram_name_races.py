#!/usr/bin/env python3
"""Races between CPUs over the names of the RAM file systems.

Forces each interleaving of a creation, removal, rename or enumeration with
another CPU at the entry or exit of the kernel function that commits it
(-finstrument-functions), then compares random operations of three host
threads with a serial model. --controls also takes each fix out of a copy of
the source and expects its test to fail. Model coverage only: host threads
stand in for CPUs.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VFS = 'src/fs/vfs.cpp'
SOURCES = (VFS, 'src/smp/smp.cpp', 'src/arch/arch.cpp', 'src/arch/terminal_power.cpp', 'src/arch/x86_64/ops.cpp',
           'src/memory/memory.cpp')
# The test that covers a fix, and the edits (text, replacement) that take the fix out.
CONTROLS = (
    ('created', (
        ('            if (auto status = node->retain(); !status)\n            {\n                node->discard();\n'
         '                return status;\n            }\n            PathReference held({node, resolved.object.mount_id});\n',
         '            PathReference held({node, resolved.object.mount_id});\n'),
        ('                add_socket_reference(held.handle());\n            }\n            return held;\n        }\n    );\n',
         '                add_socket_reference(held.handle());\n            }\n'
         '            if (auto status = node->retain(); !status) { held.handle_ = {}; return status; }\n'
         '            return held;\n        }\n    );\n'))),
    ('removal', (
        ('if (!entry || entry->node != &expected)', 'if (static_cast<void>(expected), !entry)'),)),
    ('rename', (
        ('if (source != &expected || target != expected_target)',
         'if (static_cast<void>(expected), static_cast<void>(expected_target), !source)'),)),
    ('retries', (
        ('for (usize i = 0; i < 4; ++i)', 'for (usize i = 0; i < 5; ++i)'),)),
    ('provider', (
        ('    return move_child(old_name, check.source, *parent, new_name, check.target, check.from, check.to);',
         '    static_cast<void>(check); auto status = rename(old_name, destination, new_name);\n'
         '    return status ? Result<bool>{true} : Result<bool>{status};'),)),
    ('access', (
        ('entry_access(context, metadata_, &child.metadata_)',
         'entry_access((static_cast<void>(context), ResolveContext{}), metadata_, &child.metadata_)'),)),
    ('enumeration', (
        ('const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr);\n'
         '    std::optional<smp::ScopedSpinLock> guard;\n    if (!owner_)',
         'const TopologyGuard topology(shm_ ? &owner_->ram_topology_ : nullptr);\n'
         '    std::optional<smp::ScopedSpinLock> guard;\n    if (!shm_)'),)),
    ('parent', (
        ('if (auto status = entry_access(context, metadata_); !status)\n    {\n        return status;\n    }\n    if (name.empty())',
         'static_cast<void>(context);\n    if (name.empty())'),)),
    ('random', (
        ('&& (!final || trailing || policy == FinalComponent::follow || policy == FinalComponent::create_target)',
         '&& (trailing || policy == FinalComponent::follow || policy == FinalComponent::create_target)'),)),
    ('rollback', (
        ('void RamNode::discard()\n{\n    smp::ScopedSpinLock guard(lock_);\n', 'void RamNode::discard()\n{\n'),)),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default='g++')
    parser.add_argument('--sanitize', choices=('address,undefined', 'thread'))
    parser.add_argument('--controls', action='store_true')
    parser.add_argument('--rounds', type=int, default=4000)
    parser.add_argument('--seed', type=int, default=1)
    args = parser.parse_args()
    flags = ['-std=c++23', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-pmf-conversions', '-pthread', '-ffunction-sections',
             '-fdata-sections', '-DOK_ARCH_TARGET_X86_64', '-DOK_HOSTED_LOCK_MODEL', '-DOK_LOCK_DEBUG', f'-I{ROOT / "include"}']
    if args.sanitize:
        flags += [f'-fsanitize={args.sanitize}', '-fno-omit-frame-pointer', '-g']
    with tempfile.TemporaryDirectory(prefix='ok-ram-name-races-') as directory:
        output = Path(directory)

        def compiled(source, name, *more):
            target = output / (name + '.o')
            subprocess.run([args.cxx, *flags, *more, '-c', str(source), '-o', str(target)], check=True)
            return str(target)

        def linked(name, *objects):
            program = output / name
            subprocess.run([args.cxx, *flags, '-Wl,--gc-sections', *objects, '-o', str(program)], check=True)
            return str(program)

        others = [compiled(ROOT / source, Path(source).stem + str(index)) for index, source in enumerate(SOURCES[1:])]
        test = compiled(ROOT / 'tests/host/ram_name_race_tests.cpp', 'test', '-fno-access-control')
        # First the instrumented object: the linker keeps its copies of the
        # inline functions, spin_pause among them.
        fixed = linked('races', compiled(ROOT / VFS, 'vfs', '-finstrument-functions'), test, *others)
        subprocess.run([fixed, 'all', str(args.rounds), str(args.seed)], check=True)
        if not args.controls:
            return
        for case, edits in CONTROLS:
            text = (ROOT / VFS).read_text()
            for fix, without in edits:
                if text.count(fix) != 1:
                    raise ValueError(f'the {case} control does not match the source')
                text = text.replace(fix, without)
            source = output / f'{case}.cpp'
            source.write_text(text)
            program = linked(f'without-{case}', compiled(source, case, '-finstrument-functions', f'-I{(ROOT / VFS).parent}'), test, *others)
            result = subprocess.run([program, case], stderr=subprocess.PIPE, text=True)
            expected = 'FAIL no serial order:' if case == 'random' else 'FAIL '
            if result.returncode != 1 or not result.stderr.startswith(expected):
                raise ValueError(f'the {case} test did not fail without its fix: {result.returncode} {result.stderr}')
            print(f'control {case}: {result.stderr.splitlines()[0]}')


if __name__ == '__main__':
    main()

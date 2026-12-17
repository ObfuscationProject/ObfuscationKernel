#!/usr/bin/env python3
"""Hosted model of 255-byte ext4 names and AF_UNIX sockets on ext4 (scope=model).

Builds tests/host/ext4_names_sockets_tests.cpp (the real POSIX service, VFS and
durable ext4 writer) and tests/host/vfs_socket_path_tests.cpp (socket path
ownership in the RAM namespace and on providers) with the host compiler, then,
per journalled mke2fs profile and block size:

1. mutate: names of 31-255 bytes created, renamed, linked and removed through
   POSIX; a 256-byte name refused with ENAMETOOLONG; 70 long names read back
   through paged getdents; AF_UNIX listeners bound on ext4 (a socket inode
   per bind, a 255-byte socket name, EADDRINUSE, ECONNREFUSED after close,
   unlink of a bound path).
2. e2fsck -fn clean; debugfs sees the socket inodes (mode 0140xxx, no blocks,
   no extents flag) and the 255-byte names.
3. verify: a remount reads everything back and rebinds after unlink;
   e2fsck -fn clean again.

  test_ext4_names_sockets.py [--cxx CXX] [--sanitize] [--output DIR]
"""
import argparse
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_ext4_durable as durable  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = (
    'tests/host/ext4_realtime_model.cpp',
    'src/sched/scheduler.cpp', 'src/sched/descriptions.cpp', 'src/sched/process.cpp', 'src/memory/memory.cpp',
    'src/net/native_udp.cpp', 'src/posix/posix.cpp', 'src/posix/fd.cpp', 'src/posix/path.cpp',
    'src/posix/process.cpp', 'src/fs/vfs.cpp', 'src/fs/ext4_fs.cpp', 'src/fs/ext4_journal.cpp',
    'src/fs/ext4_extent_tree.cpp', 'src/fs/ext4_htree.cpp', 'src/fs/ext4_page_cache.cpp', 'src/fs/ext4_inline.cpp',
    'src/fs/page_cache.cpp', 'src/memory/slab.cpp', 'src/memory/physical_map.cpp', 'src/driver/driver.cpp',
    'src/smp/smp.cpp', 'src/arch/arch.cpp', 'src/arch/terminal_power.cpp', 'src/syscall/linux.cpp',
    'src/arch/x86_64/ops.cpp',
)
PROFILES = ('csum-htree', 'modern')


def build(cxx, sanitize, sources, output):
    subprocess.run([*shlex.split(cxx), '-std=c++23', '-O1' if sanitize else '-O2', '-g', '-Wall', '-Wextra',
                    '-Wpedantic', '-Werror', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                    *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
                      if sanitize else []),
                    '-DOK_ARCH_TARGET_X86_64', f'-I{ROOT / "include"}', *(str(ROOT / s) for s in sources),
                    '-o', str(output)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ok-ext4-names-') as temporary:
        out = args.output or Path(temporary)
        out.mkdir(parents=True, exist_ok=True)
        app = out / 'ext4-names-sockets'
        build(args.cxx, args.sanitize, ('tests/host/ext4_names_sockets_tests.cpp', *RUNTIME), app)
        socket_paths = out / 'vfs-socket-path'
        build(args.cxx, args.sanitize, ('tests/host/vfs_socket_path_tests.cpp', 'src/fs/vfs.cpp',
                                        'src/smp/smp.cpp', 'src/arch/arch.cpp', 'src/arch/x86_64/ops.cpp',
                                        'src/memory/memory.cpp', 'src/memory/slab.cpp',
                                        'src/memory/physical_map.cpp', 'src/driver/driver.cpp'), socket_paths)
        result = subprocess.run([str(socket_paths)], capture_output=True, text=True)
        if result.returncode:
            raise SystemExit(f'FAIL socket path ownership model:\n{result.stdout}{result.stderr}')
        print('PASS socket path ownership model (RAM namespace and provider socket inodes)', flush=True)
        for profile in PROFILES:
            for block_size in ('1024', '4096'):
                label = f'{profile}/{block_size}'
                image = out / f'names-{profile}-{block_size}.img'
                durable.mkfs(image, block_size, durable.PROFILES[profile], '32M')
                print(durable.run([str(app), str(image)]).stdout.strip(), f'[{label}]', flush=True)
                durable.fsck_clean(image, f'{label} after mutate')
                stat = durable.debugfs(image, 'stat /names/wayland-0')
                mode = re.search(r'Mode:\s+(\d+)', stat)
                flags = re.search(r'Flags: (0x[0-9a-f]+)', stat)
                kind = re.search(r'Type: (\w+)', stat)
                blocks = re.search(r'^(?:BLOCKS|EXTENTS):(.*)$', stat, re.M)
                if not kind or kind[1] != 'socket' or not flags or int(flags[1], 16) or not mode or \
                        (blocks and blocks[1].strip()) or 'Blockcount: 0' not in stat:
                    raise SystemExit(f'FAIL {label}: /names/wayland-0 is not a plain socket inode:\n{stat}')
                listing = durable.debugfs(image, 'ls -l /names')
                longest = max(len(name) for name in re.findall(r'\s(n\d+-\S*)', listing))
                if longest != 255:
                    raise SystemExit(f'FAIL {label}: debugfs lists no 255-byte name (longest {longest})')
                print(durable.run([str(app), str(image), 'verify']).stdout.strip(), f'[{label}]', flush=True)
                durable.fsck_clean(image, f'{label} after verify')
                print(f'PASS {label}: e2fsck -fn clean, debugfs sees socket inodes and 255-byte names', flush=True)


if __name__ == '__main__':
    main()

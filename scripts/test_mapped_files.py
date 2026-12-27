"""Hosted native VM and durable ext4 integration, with the record-based mock backend."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from test_ext4_durable import BASE, ROOT, SOURCES, fsck_clean, mkfs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--eager', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='mapped-files-') as directory:
        work = Path(directory)
        binary = work / 'mapped-files'
        sources = ['tests/host/native_vm_tests.cpp', 'src/sched/process.cpp', 'src/fs/vfs.cpp', *SOURCES[1:]]
        subprocess.run([*shlex.split(args.cxx), '-std=c++23', '-O1', '-Wall', '-Wextra', '-Wpedantic',
                        '-Werror', '-fno-exceptions', '-ffunction-sections', '-fdata-sections',
                        '-Wl,--gc-sections', '-DOK_ARCH_TARGET_X86_64', '-DOK_LOCK_DEBUG',
                        '-DOK_HOSTED_EXT4_MAPPINGS', '-DOK_HOSTED_LOCK_MODEL',
                        *([] if args.eager else ['-DOK_NATIVE_COW_FORK']),
                        '-I', ROOT / 'include', *(ROOT / source for source in sources), '-o', binary], check=True)
        for block_size in (1024, 2048, 4096):
            image = work / f'mapped-{block_size}.img'
            mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
            subprocess.run([binary, image], check=True)
            fsck_clean(image, f'mapped files/{block_size}')
            print(f'PASS hosted shared file mappings and e2fsck ({block_size})', flush=True)
            if block_size == 4096:
                image = work / 'enospc.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                subprocess.run([binary, image, 'enospc'], check=True)
                fsck_clean(image, 'mapped ENOSPC')
                image = work / 'failure.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                subprocess.run([binary, image, 'failure'], check=True)


if __name__ == '__main__':
    main()

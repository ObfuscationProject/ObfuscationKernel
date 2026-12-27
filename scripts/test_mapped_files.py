"""Hosted native VM and durable ext4 integration, with the record-based mock backend."""
import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile

from test_ext4_durable import BASE, ROOT, SOURCES, debugfs, fsck_clean, mkfs


def needs_recovery(image):
    with open(image, 'rb') as volume:
        volume.seek(1024 + 96)
        return bool(volume.read(1)[0] & 4)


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
                image = work / 'reclaim.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                subprocess.run([binary, image, 'reclaim'], check=True)
                fsck_clean(image, 'mapped orphan release')
                image = work / 'recovery-flag.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                subprocess.run([binary, image, 'recovery-flag'], check=True)
                if not needs_recovery(image):
                    raise SystemExit('FAIL a barrier after data loss cleared needs_recovery before freeze')
                print('PASS mapped loss keeps needs_recovery through later barriers', flush=True)
                # A shutdown that finds no space goes on, unsealed. Both the
                # kernel and e2fsck then recover a consistent volume.
                image = work / 'shutdown.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                result = subprocess.run([binary, image, 'shutdown'], check=True, stdout=subprocess.PIPE, text=True)
                print(result.stdout, end='', flush=True)
                lost = re.search(r'^OK_STORAGE_LOST file="(?:db|link)" inode=(\d+) bytes=4103 reason=\S.*$',
                                 result.stdout, re.M)
                if not lost or f'Inode: {lost[1]} ' not in debugfs(image, 'stat db'):
                    raise SystemExit('FAIL shutdown did not name the file it lost data of')
                if not needs_recovery(image):
                    raise SystemExit('FAIL shutdown marked the volume clean')
                checked = work / 'shutdown-e2fsck.img'
                shutil.copyfile(image, checked)
                if subprocess.run(['e2fsck', '-fy', checked], stdout=subprocess.DEVNULL).returncode not in (0, 1):
                    raise SystemExit('FAIL e2fsck could not recover the unsealed volume')
                fsck_clean(checked, 'unsealed volume after e2fsck')
                subprocess.run([binary, checked, 'next-start'], check=True)
                subprocess.run([binary, image, 'next-start'], check=True)
                if needs_recovery(image):
                    raise SystemExit('FAIL the next start left the volume unclean')
                fsck_clean(image, 'unsealed volume after the next start')
                image = work / 'failure.img'
                mkfs(image, block_size, BASE + ',dir_index,metadata_csum', '32M')
                subprocess.run([binary, image, 'failure'], check=True)


if __name__ == '__main__':
    main()

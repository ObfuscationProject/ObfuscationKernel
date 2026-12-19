#!/usr/bin/env python3
"""Linux ext4 round trip for the durable writer (scope=model+linux-guest).

A pinned Debian kernel boots only inside QEMU (TCG, no network) with a
generated initramfs whose PID 1 is tests/linux/ext4_roundtrip_init.c; the
durable writer runs hosted (ext4-durable-test, the same program as
test_ext4_durable.py). Per profile:

1. The durable writer fills a fresh mke2fs image; e2fsck -fn clean.
2. Linux mounts it: its tree must equal the writer's. Linux then writes
   (delayed allocation, a fragmented file, an indexed directory, symlinks,
   hard links, renames, unlinks, truncation), unmounts; e2fsck -fn clean.
3. The durable writer reads Linux's tree back exactly, writes more (inserts
   and removals in its indexed directory); e2fsck -fn clean; Linux reads the
   result back exactly.
4. Dirty journal: Linux creates files with a sync every ten and QEMU is
   killed mid-stream. The image must need recovery; the durable writer
   replays it and e2fsck -fy replays a copy: both trees must be equal and
   both images e2fsck -fn clean; Linux then reads the replayed image back.

The kernel package is pinned by URL and SHA-256 (as listed in Debian's
bookworm Packages index); the extracted vmlinuz and modules are recorded in
LINUX_DIR/manifest.json and re-verified on every run. A receipt with the
hashes, commands and logs is written to OUTPUT/receipt.json.

  test_ext4_linux_roundtrip.py --qemu QEMU [--linux-dir DIR] [--fetch]
                               [--output DIR] [--seeds N]
"""
import argparse
import hashlib
import json
import os
import random
import re
import select
import shutil
import stat
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_ext4_durable as durable  # noqa: E402

ROOT = durable.ROOT
PIN = {
    'distribution': 'Debian 12 (bookworm) main/binary-amd64',
    'package': 'linux-image-6.1.0-50-amd64',
    'version': '6.1.176-1',
    'url': 'https://deb.debian.org/debian/pool/main/l/linux-signed-amd64/'
           'linux-image-6.1.0-50-amd64_6.1.176-1_amd64.deb',
    'size': 70305560,
    'sha256': '7b5597492a0a65aee61985a492e6bcc3f2cde830072a0e3b3d8c7e1b90279bd3',
    'release': '6.1.0-50-amd64',
}
MODULES = ['kernel/lib/crc16.ko', 'kernel/crypto/crc32c_generic.ko', 'kernel/arch/x86/crypto/crc32c-intel.ko',
           'kernel/lib/libcrc32c.ko', 'kernel/fs/mbcache.ko', 'kernel/fs/jbd2/jbd2.ko', 'kernel/fs/ext4/ext4.ko',
           'kernel/drivers/virtio/virtio.ko', 'kernel/drivers/virtio/virtio_ring.ko',
           'kernel/drivers/virtio/virtio_pci_legacy_dev.ko', 'kernel/drivers/virtio/virtio_pci_modern_dev.ko',
           'kernel/drivers/virtio/virtio_pci.ko', 'kernel/drivers/block/virtio_blk.ko']
COMMANDS = []


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def run(argv, **kw):
    COMMANDS.append(' '.join(str(a) for a in argv))
    return durable.run(argv, **kw)


def prepare_linux(directory, fetch):
    """Returns (vmlinuz, [modules]) after checking the pin and the manifest."""
    deb = directory / 'download' / PIN['url'].rsplit('/', 1)[1]
    manifest_path = directory / 'manifest.json'
    if not manifest_path.exists():
        if not deb.exists():
            if not fetch:
                raise SystemExit(f'FAIL {deb} is missing; rerun with --fetch to download the pinned package')
            deb.parent.mkdir(parents=True, exist_ok=True)
            partial = deb.with_suffix('.partial')
            with urllib.request.urlopen(PIN['url'], timeout=120) as response, open(partial, 'wb') as out:
                shutil.copyfileobj(response, out)
            partial.rename(deb)
        if deb.stat().st_size != PIN['size'] or sha256(deb) != PIN['sha256']:
            raise SystemExit(f'FAIL {deb} does not match the pinned SHA-256')
        work = directory / 'extract'
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir()
        subprocess.run(['ar', 'x', str(deb)], cwd=work, check=True)
        prefix = f'./lib/modules/{PIN["release"]}/'
        members = [f'./boot/vmlinuz-{PIN["release"]}'] + [prefix + m for m in MODULES]
        subprocess.run(['tar', '-xf', 'data.tar.xz', *members], cwd=work, check=True)
        (directory / 'modules').mkdir(exist_ok=True)
        shutil.copy(work / members[0], directory / 'vmlinuz')
        for module in MODULES:
            shutil.copy(work / (prefix + module), directory / 'modules' / Path(module).name)
        shutil.rmtree(work)
        files = {'vmlinuz': sha256(directory / 'vmlinuz')}
        for module in MODULES:
            name = 'modules/' + Path(module).name
            files[name] = sha256(directory / name)
        manifest = dict(PIN, files=files, note='package SHA-256 as listed in the bookworm main/binary-amd64 '
                        'Packages index; InRelease signature not checked on this host (no Debian keyring)')
        manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
    manifest = json.loads(manifest_path.read_text())
    for key in ('package', 'version', 'url', 'sha256', 'release'):
        if manifest.get(key) != PIN[key]:
            raise SystemExit(f'FAIL manifest {key} differs from the pin')
    for name, digest in manifest['files'].items():
        if sha256(directory / name) != digest:
            raise SystemExit(f'FAIL {directory / name} does not match manifest.json')
    return manifest


def cpio_newc(entries, output):
    """entries: (name, mode, data bytes, rdev major, rdev minor)."""
    blob = bytearray()

    def pad():
        while len(blob) % 4:
            blob.append(0)

    for inode, (name, mode, data, major, minor) in enumerate(entries + [('TRAILER!!!', 0, b'', 0, 0)], 1):
        encoded = name.encode() + b'\0'
        fields = [inode, mode, 0, 0, 1, 0, len(data), 0, 0, major, minor, len(encoded), 0]
        blob += b'070701' + b''.join(b'%08X' % field for field in fields)
        blob += encoded
        pad()
        blob += data
        pad()
    output.write_bytes(bytes(blob))


def build_initramfs(linux_dir, work):
    init = work / 'init'
    run(['gcc', '-static', '-O2', '-Wall', '-Wextra', '-Werror', '-o', init,
         ROOT / 'tests/linux/ext4_roundtrip_init.c'])
    entries = [('dev', stat.S_IFDIR | 0o755, b'', 0, 0), ('dev/console', stat.S_IFCHR | 0o600, b'', 5, 1),
               ('proc', stat.S_IFDIR | 0o755, b'', 0, 0), ('sys', stat.S_IFDIR | 0o755, b'', 0, 0),
               ('mnt', stat.S_IFDIR | 0o755, b'', 0, 0), ('modules', stat.S_IFDIR | 0o755, b'', 0, 0),
               ('init', stat.S_IFREG | 0o755, init.read_bytes(), 0, 0)]
    for module in sorted((linux_dir / 'modules').glob('*.ko')):
        entries.append(('modules/' + module.name, stat.S_IFREG | 0o644, module.read_bytes(), 0, 0))
    initrd = work / 'initrd.cpio'
    cpio_newc(entries, initrd)
    return initrd


class GuestExited(RuntimeError):
    def __init__(self, message, booted):
        super().__init__(message)
        self.booted = booted


def booted_guest(record, start):
    """QEMU on this host has exited during firmware or kernel boot at times;
    a guest that never reached PID 1 is restarted once and the restart noted."""
    for attempt in (1, 2):
        guest = start()
        try:
            guest.wait(lambda: b'OK_LINUX_BOOT' in guest.serial, 300)
            return guest
        except GuestExited as error:
            if error.booted or attempt == 2:
                raise
            record['restarts'].append(str(error))
            print(f'NOTE restarted a guest that exited before PID 1: {error}', flush=True)


class Linux:
    def __init__(self, args, linux_dir, initrd, image, mode, log, xattr=False):
        self.log = log
        self.serial = bytearray()
        # The guest clock runs two minutes behind the host: the RTC rounds
        # seconds, and a superblock time even a second in the future makes
        # e2fsck -fn speak.
        base = time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(time.time() - 120))
        self.argv = [str(args.qemu), '-machine', 'pc', '-m', '512M', '-nographic', '-no-reboot', '-nic', 'none',
                     '-rtc', f'base={base}',
                     '-kernel', str(linux_dir / 'vmlinuz'), '-initrd', str(initrd),
                     '-append', f'console=ttyS0 panic=-1 loglevel=4 okmode={mode} okxattr={int(xattr)}',
                     '-drive', f'file={image},format=raw,if=virtio']
        COMMANDS.append(' '.join(self.argv))
        self.process = subprocess.Popen(self.argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT)

    def wait(self, predicate, timeout):
        deadline = time.monotonic() + timeout
        while not predicate():
            if time.monotonic() > deadline:
                self.kill()
                raise RuntimeError(f'Linux guest timed out ({self.log.name})')
            ready, _, _ = select.select([self.process.stdout], [], [], 0.2)
            if ready:
                chunk = os.read(self.process.stdout.fileno(), 65536)
                if not chunk:
                    try:
                        self.process.wait(timeout=30)
                    except subprocess.TimeoutExpired:
                        pass
                    break
                self.serial += chunk
                self.log.write_bytes(bytes(self.serial))
            elif self.process.poll() is not None:
                # QEMU exited between the select and the poll: what it wrote
                # last is still in the pipe, so read it to the end first.
                while chunk := os.read(self.process.stdout.fileno(), 65536):
                    self.serial += chunk
                self.log.write_bytes(bytes(self.serial))
                break
        if b'OK_LINUX_FAIL' in self.serial:
            raise RuntimeError('Linux guest failed: ' +
                               re.search(rb'OK_LINUX_FAIL[^\r\n]*', self.serial)[0].decode(errors='replace'))
        if not predicate():
            self.kill()
            raise GuestExited(f'Linux guest exited early, code {self.process.returncode} ({self.log.name})',
                              b'OK_LINUX_BOOT' in self.serial)

    def finish(self, timeout):
        self.wait(lambda: self.process.poll() is not None, timeout)
        if b'OK_LINUX_EXIT code=0' not in self.serial:
            raise RuntimeError(f'Linux guest did not exit cleanly, QEMU exit status {self.process.returncode} '
                               f'({self.log.name})')

    def kill(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        self.log.write_bytes(bytes(self.serial))

    def tree(self, label):
        text = self.serial.decode(errors='replace').replace('\r', '')
        match = re.search(rf'OK_TREE_BEGIN {label}\n(.*?)OK_TREE_END {label} lines=(\d+)', text, re.S)
        if not match:
            raise RuntimeError(f'Linux printed no {label} tree')
        lines = sorted(line[2:] for line in match[1].splitlines() if line.startswith('T '))
        if len(lines) != int(match[2]):
            raise RuntimeError(f'Linux {label} tree is truncated')
        return lines


def ours(app, image, mode='tree'):
    out = run([app, image, mode]).stdout
    return sorted(line for line in out.splitlines() if line[:2] in ('d ', 'f ', 'l ', 's '))


def same(label, mine, theirs):
    if mine != theirs:
        missing = [line for line in theirs if line not in mine][:5]
        extra = [line for line in mine if line not in theirs][:5]
        raise SystemExit(f'FAIL {label}: trees differ; only Linux: {missing}; only durable writer: {extra}')


def lane(args, app, linux_dir, initrd, out, block_size, profile, seeds, record, size='64M'):
    label = f'{profile}/{block_size}' + ('' if size == '64M' else f'/{size}')
    image = out / f'linux-{profile}-{block_size}.img'
    durable.mkfs(image, block_size, durable.PROFILES[profile], size, 16384)
    print(run([app, image, 'write']).stdout.strip().splitlines()[-1], f'[{label}]', flush=True)
    durable.fsck_clean(image, f'{label} after durable write')
    mine = ours(app, image)
    durable.fsck_clean(image, f'{label} after durable tree')
    xattr = 'ext_attr' in durable.PROFILES[profile]
    guest = booted_guest(record, lambda: Linux(args, linux_dir, initrd, image, 'write',
                                               out / f'{profile}-{block_size}-write.log', xattr))
    guest.finish(args.timeout)
    same(f'{label} Linux reads the durable image', mine, guest.tree('before'))
    after = guest.tree('after')
    durable.fsck_clean(image, f'{label} after Linux writes')
    same(f'{label} durable writer reads Linux writes', ours(app, image), after)
    durable.fsck_clean(image, f'{label} after durable read-back')
    if 'inline_data' in durable.PROFILES[profile]:
        flags = re.search(r'Flags: (0x[0-9a-f]+)', durable.debugfs(image, 'stat /linux/tiny'))
        if not flags or not int(flags[1], 16) & 0x10000000:
            raise SystemExit(f'FAIL {label}: Linux did not store /linux/tiny inline')
        ours(app, image, 'linux-inline')
        durable.fsck_clean(image, f'{label} after converting Linux inline inodes')
    if xattr:
        shared = re.search(r'File ACL: (\d+)', durable.debugfs(image, 'stat /linux/xattr-a'))
        shared_b = re.search(r'File ACL: (\d+)', durable.debugfs(image, 'stat /linux/xattr-b'))
        if not shared or not shared_b or shared[1] != shared_b[1] or shared[1] == '0':
            raise SystemExit(f'FAIL {label}: Linux did not share one EA block between the attribute files')
        ours(app, image, 'linux-attributes')
        durable.fsck_clean(image, f'{label} after durable release of a shared EA block')
    run([app, image, 'extend'])
    durable.fsck_clean(image, f'{label} after durable extend on Linux image')
    mine = ours(app, image)
    guest = booted_guest(record, lambda: Linux(args, linux_dir, initrd, image, 'tree',
                                               out / f'{profile}-{block_size}-reread.log'))
    guest.finish(args.timeout)
    same(f'{label} Linux reads the durable extension', mine, guest.tree('before'))
    if xattr and (b'OK_XATTR path=/linux/xattr-b ok=1' not in guest.serial or b'xattr-a' in guest.serial):
        raise SystemExit(f'FAIL {label}: the kept shared attribute did not read back on Linux')
    durable.fsck_clean(image, f'{label} after Linux re-read')
    print(f'PASS linux round trip {label}: durable->Linux {len(mine)} nodes, Linux->durable '
          f'{len(after)} nodes, e2fsck -fn clean at every step', flush=True)
    record['round_trips'].append({'profile': label, 'nodes_after_linux': len(after), 'nodes_final': len(mine)})
    rng = random.Random(f'{label}')
    for seed in range(seeds):
        cut = out / f'dirty-{profile}-{block_size}-{seed}.img'
        shutil.copy(image, cut)
        guest = booted_guest(record, lambda: Linux(args, linux_dir, initrd, cut, 'dirty',
                                                   out / f'{profile}-{block_size}-dirty-{seed}.log'))
        wanted = 3 + seed * 2
        guest.wait(lambda: len(re.findall(rb'DIRTY \d+', guest.serial)) >= wanted, args.timeout)
        delay = rng.uniform(0.05, 1.5)
        end = time.monotonic() + delay
        guest.wait(lambda: time.monotonic() >= end, delay + 5)
        guest.kill()
        synced = int(re.findall(rb'DIRTY (\d+)', guest.serial)[-1])
        header = run(['dumpe2fs', '-h', cut]).stdout
        if 'needs_recovery' not in header:
            raise SystemExit(f'FAIL {label} dirty {seed}: Linux left no journal to replay')
        theirs = cut.with_suffix('.e2fsck.img')
        shutil.copy(cut, theirs)
        result = run(['e2fsck', '-fy', theirs], check=False)
        if result.returncode not in (0, 1):
            raise SystemExit(f'FAIL {label} dirty {seed}: e2fsck -fy exited {result.returncode}')
        durable.fsck_clean(theirs, f'{label} dirty {seed} e2fsck-replayed')
        replayed = ours(app, cut)
        durable.fsck_clean(cut, f'{label} dirty {seed} durable-replayed')
        same(f'{label} dirty {seed}: durable replay equals e2fsck replay', replayed, ours(app, theirs))
        names = [line for line in replayed if line.startswith('f /dirty/file-')]
        if len(names) < synced:
            raise SystemExit(f'FAIL {label} dirty {seed}: {len(names)} files after replay, {synced} were synced')
        guest = booted_guest(record, lambda: Linux(args, linux_dir, initrd, cut, 'tree',
                                                   out / f'{profile}-{block_size}-dirty-{seed}-reread.log'))
        guest.finish(args.timeout)
        same(f'{label} dirty {seed}: Linux reads the durable replay', replayed, guest.tree('before'))
        print(f'PASS linux dirty journal {label} #{seed}: killed {delay:.2f}s after {synced} synced creates, '
              f'{len(names)} files after durable replay, equal to e2fsck replay, Linux re-read, '
              f'e2fsck -fn clean', flush=True)
        record['dirty'].append({'profile': label, 'seed': seed, 'synced': synced, 'files': len(names),
                                'delay': round(delay, 3)})
        theirs.unlink()
        cut.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--qemu', required=True, type=Path)
    parser.add_argument('--linux-dir', type=Path, default=Path.home() / '.cache/storage-durable/linux-6.1-debian')
    parser.add_argument('--fetch', action='store_true', help='download the pinned package if it is missing')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--seeds', type=int, default=2)
    parser.add_argument('--timeout', type=float, default=300)
    parser.add_argument('--cxx', default='g++')
    args = parser.parse_args()
    out = args.output or Path(durable.tempfile.mkdtemp(prefix='ok-ext4-linux-'))
    out.mkdir(parents=True, exist_ok=True)
    manifest = prepare_linux(args.linux_dir, args.fetch)
    initrd = build_initramfs(args.linux_dir, out)
    app = out / 'ext4-durable-test'
    run([args.cxx, '-std=c++23', '-O2', '-g', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-DOK_ARCH_TARGET_X86_64',
         '-I' + str(ROOT / 'include'), *(ROOT / s for s in durable.SOURCES), '-o', app])
    record = {'scope': 'hosted durable writer + pinned Linux kernel in QEMU (TCG); no hardware',
              'linux': {k: manifest[k] for k in ('distribution', 'package', 'version', 'url', 'sha256', 'release')},
              'linux_files': manifest['files'], 'initrd_sha256': sha256(initrd),
              'init_sha256': sha256(out / 'init'), 'qemu': str(args.qemu),
              'qemu_version': subprocess.run([str(args.qemu), '--version'], capture_output=True,
                                             text=True).stdout.splitlines()[0],
              'e2fsck': subprocess.run(['e2fsck', '-V'], capture_output=True, text=True).stderr.splitlines()[0],
              'round_trips': [], 'dirty': [], 'restarts': [], 'commands': COMMANDS, 'status': 'running'}
    try:
        for block_size, profile, size in (('4096', 'csum-htree', '64M'), ('1024', 'csum-htree', '64M'),
                                          ('4096', 'plain-journal', '64M'), ('1024', 'wide', '300M'),
                                          ('4096', 'uninit', '64M'), ('4096', 'modern', '64M'),
                                          ('4096', 'inline', '64M')):
            lane(args, app, args.linux_dir, initrd, out, block_size, profile, args.seeds, record, size)
        record['status'] = 'passed'
        print('PASS Linux ext4 round trip and dirty-journal replay (Debian '
              f'{manifest["release"]} in QEMU, durable writer hosted)', flush=True)
    finally:
        record['logs'] = sorted(p.name for p in out.glob('*.log'))
        if record['status'] != 'passed':
            record['status'] = 'failed'
        (out / 'receipt.json').write_text(json.dumps(record, indent=2) + '\n')


if __name__ == '__main__':
    main()

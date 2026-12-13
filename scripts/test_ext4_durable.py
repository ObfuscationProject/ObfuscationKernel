#!/usr/bin/env python3
"""Hosted durable-ext4 lanes (scope=model): Linux round trip, JBD2 replay and a
power-cut matrix, all against e2fsprogs-made images and checked by e2fsck.

  test_ext4_durable.py [--cxx g++] [--sanitize] [--output DIR] [--quick]

1. Round trip, per block size and feature profile: mke2fs makes the image, the
   durable writer mutates it (files, extent-tree growth to depth 2, htree with
   an index-node level, symlinks, links, renames, orphans, uninitialised
   groups), `e2fsck -fn` must exit 0, debugfs confirms the htree and extent
   shapes and the clean journal, the writer reads it back read-only without a
   write, debugfs writes into it, `e2fsck -fyD` re-indexes every directory and
   the writer reads and extends the e2fsprogs-built indexes, `e2fsck -fn` again.
2. Foreign journal replay: debugfs (jo/jw/jc) commits transactions with and
   without checksum v3 and a revoke record; the writer refuses a read-only
   mount, replays on a writable one, and must match e2fsck's own replay.
3. Own journal, independent recovery: images cut right after commit FLUSHes
   (before checkpoint) are recovered by this writer and by e2fsck; both trees
   must agree and both images must be clean.
4. Power-cut matrix: every device operation of a 76/209-step workload is a cut
   point with four survival policies (flushed only, all issued, a reordered
   subset, a torn newest write); each recovery must match a step boundary no
   older than the last batch committed before the cut, and pass e2fsck -fn.
   Policies (OK_EXT4_MODE): batched with page-cache write-back (the default),
   batched write-through, and one transaction per operation.
5. Refusals: 64bit/orphan_file default ext4 and a bad superblock checksum are
   rejected without a single write.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ['tests/host/ext4_durable_tests.cpp', 'src/fs/ext4_fs.cpp', 'src/fs/ext4_journal.cpp',
           'src/fs/ext4_extent_tree.cpp', 'src/fs/ext4_htree.cpp', 'src/fs/ext4_page_cache.cpp',
           'src/fs/page_cache.cpp', 'src/memory/memory.cpp', 'src/memory/slab.cpp', 'src/memory/physical_map.cpp',
           'tests/host/ext4_realtime_model.cpp']
BASE = 'none,has_journal,extent,filetype,sparse_super,large_file'
PROFILES = {
    'csum-htree': BASE + ',metadata_csum,dir_index',
    'plain-journal': BASE + ',dir_index',
    'linux-like': BASE + ',metadata_csum,dir_index,flex_bg,resize_inode,dir_nlink,extra_isize,huge_file',
}


def run(argv, check=True, mode=None, **kw):
    env = dict(os.environ)
    if mode:
        env['OK_EXT4_MODE'] = mode
    result = subprocess.run([str(a) for a in argv], text=True, capture_output=True, env=env, **kw)
    if check and result.returncode:
        sys.stderr.write(f'$ {" ".join(map(str, argv))}\n{result.stdout}{result.stderr}')
        raise SystemExit(f'FAIL: {argv[0]} exited {result.returncode}')
    return result


def fsck_clean(image, label):
    # Clean means exit 0 and no message at all, optimisation prompts included.
    result = run(['e2fsck', '-fn', image], check=False)
    body = [line for line in result.stdout.splitlines()[1:]
            if not line.startswith('Pass ') and line.strip() and not re.match(r'^\S+: \d+/\d+ files', line)]
    if result.returncode or body:
        raise SystemExit(f'FAIL {label}: e2fsck -fn exit {result.returncode}\n{result.stdout}{result.stderr}')


def debugfs(image, command, write=False):
    return run(['debugfs', *(['-w'] if write else []), '-R', command, image]).stdout + ''


def mkfs(image, block_size, features, size, inodes=None):
    argv = ['mke2fs', '-q', '-t', 'ext4', '-b', block_size, '-I', '256', '-O', features,
            '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-m', '0']
    if inodes:
        argv += ['-N', inodes]
    run([*argv, image, size])


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def round_trip(app, tmp, block_size, profile, features, mode='batched'):
    label = f'{profile}/{block_size}/{mode}'
    image = tmp / f'rt-{profile}-{block_size}-{mode}.img'
    mkfs(image, block_size, features, '64M', 16384)
    out = run([app, image, 'write'], mode=mode).stdout.strip()
    fsck_clean(image, label + ' after write')
    header = run(['dumpe2fs', '-h', image]).stdout
    assert 'needs_recovery' not in header and re.search(r'Filesystem state:\s+clean', header), header
    assert re.search(r'Journal start:\s+0\b', header), header
    if 'metadata_csum' in features:
        assert 'journal_checksum_v3' in header, header
    if 'dir_index' in features:
        htree = debugfs(image, 'htree many')
        assert 'Root node dump' in htree, htree
        if block_size == 1024:
            assert re.search(r'Indirect levels: 1', htree), htree
    extents = debugfs(image, 'ex sparse.bin')
    assert re.search(r'^\s*1/\s*2\s', extents, re.M), extents
    run([app, image, 'verify'])
    before = sha(image)
    run([app, image, 'readonly'])
    assert sha(image) == before, 'read-only mount changed the image'
    # Linux tools write into the image; the writer reads it and keeps going.
    debugfs(image, 'mkdir lx-dir', write=True)
    debugfs(image, f'write {ROOT / "README.md"} lx-dir/readme', write=True)
    fsck_clean(image, label + ' after debugfs')
    run([app, image, 'verify'])
    run(['e2fsck', '-fyD', image], check=False)
    fsck_clean(image, label + ' after e2fsck -D')
    run([app, image, 'verify'])
    run([app, image, 'extend'])
    fsck_clean(image, label + ' after extend')
    print(f'PASS round trip {label}: {out}; e2fsck -fn clean after write, debugfs, -D and extend', flush=True)


def foreign_replay(app, tmp, checksum):
    label = 'csum-v3' if checksum else 'no-checksum'
    image = tmp / f'replay-{label}.img'
    mkfs(image, '1024', BASE + (',metadata_csum' if checksum else ''), '8M')
    data = tmp / 'payload.bin'
    data.write_bytes(bytes((i * 7 + 3) % 251 for i in range(3 * 1024)))
    script = tmp / 'journal.cmd'
    script.write_text(f'jo{" -c" if checksum else ""}\njw -b 6000,6001,6002 {data}\njw -r 6001\njc\n')
    run(['debugfs', '-w', '-f', script, image])
    assert 'needs_recovery' in run(['dumpe2fs', '-h', image]).stdout
    run([app, image, 'reject-ro'])
    theirs = tmp / f'replay-{label}-e2fsck.img'
    shutil.copy(image, theirs)
    result = run(['e2fsck', '-fy', theirs], check=False)
    assert result.returncode in (0, 1), result.stdout
    report = run([app, image, 'replay']).stdout
    assert 'replayed=2 blocks=2 revoked=1' in report, report
    fsck_clean(image, label + ' replay')
    ours, reference = image.read_bytes(), theirs.read_bytes()
    for block in (6000, 6001, 6002):
        assert ours[block * 1024:(block + 1) * 1024] == reference[block * 1024:(block + 1) * 1024], block
    assert ours[6000 * 1024:6001 * 1024] == data.read_bytes()[:1024]
    assert ours[6001 * 1024:6002 * 1024] == bytes(1024)
    print(f'PASS foreign JBD2 replay ({label}): read-only refused, 2 transactions, revoke honoured, '
          'blocks equal to e2fsck replay', flush=True)


def own_recovery(app, tmp, block_size, features, stride, mode):
    label = f'own-recovery/{block_size}/{mode}'
    image = tmp / f'own-{block_size}-{mode}.img'
    mkfs(image, block_size, features, '8M')
    cuts = tmp / f'cuts-{block_size}-{mode}'
    cuts.mkdir()
    print(run([app, image, 'commit-cuts', cuts, stride], mode=mode).stdout.strip(), flush=True)
    count = 0
    for cut in sorted(cuts.glob('commit-*.img')):
        assert 'needs_recovery' in run(['dumpe2fs', '-h', cut]).stdout
        theirs = cut.with_suffix('.e2fsck.img')
        shutil.copy(cut, theirs)
        result = run(['e2fsck', '-fy', theirs], check=False)
        assert result.returncode in (0, 1), result.stdout
        fsck_clean(theirs, f'{label} {cut.name} e2fsck-recovered')
        mine = run([app, cut, 'tree']).stdout
        fsck_clean(cut, f'{label} {cut.name} writer-recovered')
        reference = run([app, theirs, 'tree']).stdout
        if mine != reference:
            raise SystemExit(f'FAIL {label} {cut.name}: recovered trees differ')
        count += 1
        cut.unlink()
        theirs.unlink()
    print(f'PASS {label}: {count} committed-not-checkpointed images; writer and e2fsck recover the same tree',
          flush=True)


def crash(app, tmp, block_size, features, size, mode):
    image = tmp / f'crash-{block_size}-{mode}.img'
    mkfs(image, block_size, features, size)
    work = tmp / f'crash-{block_size}-{mode}'
    work.mkdir()
    out = run([app, image, 'crash', work], mode=mode).stdout.strip().splitlines()
    print(f'{out[-1]} [{block_size}-byte blocks; {out[0]}; {out[1]}]', flush=True)


def enospc(app, tmp, block_size, mode):
    image = tmp / f'enospc-{block_size}-{mode}.img'
    mkfs(image, block_size, PROFILES['csum-htree'], '8M')
    out = run([app, image, 'enospc'], mode=mode).stdout.strip()
    fsck_clean(image, f'enospc {block_size} {mode}')
    check = run([app, image, 'enospc-verify'], mode=mode).stdout.strip()
    print(f'{out} [{block_size}/{mode}]; {check}; e2fsck -fn clean', flush=True)


def freeze(app, tmp, mode):
    image = tmp / f'freeze-{mode}.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '16M')
    out = run([app, image, 'freeze'], mode=mode).stdout.strip()
    header = run(['dumpe2fs', '-h', image]).stdout
    assert 'needs_recovery' not in header and re.search(r'Journal start:\s+0\b', header), header
    fsck_clean(image, f'freeze {mode}')
    dumped = run(['debugfs', '-R', 'stat /sealed.txt', image]).stdout
    assert re.search(r'Size: 12299\b', dumped), dumped
    print(f'{out} [{mode}]; e2fsck -fn clean, journal empty', flush=True)


def age(app, tmp, mode):
    image = tmp / f'age-{mode}.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '16M')
    out = run([app, image, 'age'], mode=mode).stdout.strip()
    fsck_clean(image, f'age {mode}')
    print(f'{out} [{mode}]; e2fsck -fn clean', flush=True)


def refusals(app, tmp):
    default = tmp / 'default.img'
    run(['mke2fs', '-q', '-t', 'ext4', default, '16M'])
    print(run([app, default, 'reject']).stdout.strip() + ' [mke2fs -t ext4 defaults]', flush=True)
    bad = tmp / 'bad-csum.img'
    mkfs(bad, '1024', PROFILES['csum-htree'], '8M')
    raw = bytearray(bad.read_bytes())
    raw[1024 + 0x78] ^= 0x5a  # s_volume_name, outside the checksum field
    bad.write_bytes(raw)
    print(run([app, bad, 'reject']).stdout.strip() + ' [corrupt superblock checksum]', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'g++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--output', type=Path, help='keep the binary and images in this new directory')
    parser.add_argument('--quick', action='store_true', help='one block size per lane, smaller matrix')
    args = parser.parse_args()
    for tool in ('mke2fs', 'e2fsck', 'debugfs', 'dumpe2fs'):
        if not shutil.which(tool):
            raise SystemExit(f'missing tool: {tool}')
    context = tempfile.TemporaryDirectory(prefix='ok-ext4-durable-') if not args.output else None
    tmp = Path(context.name) if context else args.output.resolve()
    if not context:
        tmp.mkdir(parents=True, exist_ok=False)
    app = tmp / 'ext4-durable-test'
    flags = ['-std=c++23', '-O1' if args.sanitize else '-O2', '-g', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
             '-DOK_ARCH_TARGET_X86_64', '-I' + str(ROOT / 'include')]
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    run([args.cxx, *flags, *(ROOT / s for s in SOURCES), '-o', app])
    print(f'compiled {app.name} ({"sanitized" if args.sanitize else "optimised"})', flush=True)
    sizes = ['1024', '4096'] if args.quick else ['1024', '2048', '4096']
    for block_size in sizes:
        for profile, features in PROFILES.items():
            if args.quick and profile == 'plain-journal' and block_size != '1024':
                continue
            round_trip(app, tmp, block_size, profile, features)
    # The write-through and per-operation policies keep their own round trip.
    for mode in ('nocache', 'per-op'):
        round_trip(app, tmp, '4096', 'csum-htree', PROFILES['csum-htree'], mode)
    for checksum in (True, False):
        foreign_replay(app, tmp, checksum)
    own_recovery(app, tmp, '1024', PROFILES['csum-htree'], 3, 'per-op')
    own_recovery(app, tmp, '1024', PROFILES['csum-htree'], 1, 'batched')
    own_recovery(app, tmp, '4096', PROFILES['plain-journal'], 9, 'per-op')
    for mode in ('batched', 'nocache', 'per-op'):
        crash(app, tmp, '1024', PROFILES['csum-htree'], '4M', mode)
    if not args.quick:
        for mode in ('batched', 'per-op'):
            crash(app, tmp, '4096', PROFILES['linux-like'], '8M', mode)
    for mode in ('batched', 'nocache', 'per-op'):
        enospc(app, tmp, '1024', mode)
    for mode in ('batched', 'per-op'):
        freeze(app, tmp, mode)
    for mode in ('batched', 'nocache'):
        age(app, tmp, mode)
    refusals(app, tmp)
    print('PASS hosted durable ext4 lanes (scope=model; no guest or hardware)', flush=True)


if __name__ == '__main__':
    main()

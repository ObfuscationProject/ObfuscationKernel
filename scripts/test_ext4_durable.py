#!/usr/bin/env python3
"""Hosted durable-ext4 lanes (scope=model): Linux round trip, JBD2 replay and a
power-cut matrix, all against e2fsprogs-made images and checked by e2fsck.

  test_ext4_durable.py [--cxx g++] [--sanitize] [--output DIR] [--quick]

0. Guest fixture: the committed header of the durable test point must hold what
   the hosted reference makes from this source (make_ext4_durable_fixture.py
   --check). A guest compares its final image with that header at boot, so a
   change of the block allocation needs a new header.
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
4. Power-cut matrix: every device operation of the mutation workload is a cut
   point with four survival policies (flushed only, all issued, a reordered
   subset, a torn newest write); each recovery must match a step boundary no
   older than the last batch committed before the cut, and pass e2fsck -fn.
   A separate batched trace mixes appends with truncation, overwrite,
   reallocation and ENOSPC. Check every survivor of this trace with e2fsck.
   Large and fragmented shrinks after 52 staged blocks use every barrier
   and seeded random cuts between barriers. Check every survivor with e2fsck.
   Policies (OK_EXT4_MODE): batched with page-cache write-back (the default),
   batched write-through, and a commit at the end of each mutation.
   Each write of the primary superblock is also torn between its sectors in
   both orders. The repair is cut at its own operations, and a superblock
   that no torn write explains must be refused without a write.
5. Refusals: bigalloc and a bad superblock checksum are
   rejected without a single write.
6. Persistent sync (OK_SYS_SYNC_PERSISTENT): with a batch open, the call on a
   file and its directory commits, checkpoints and flushes; the image taken
   right after it (no unmount, no seal) is clean, has an empty journal and
   holds the data. A second case keeps an open replacement victim and
   checks orphan recovery after directory sync. Read-only durable and
   non-journalled volumes refuse persistent sync without a write.
7. Reads: 1000 reads and listings of a maintained volume, minutes apart, stage
   access times without a commit or FLUSH; journal pressure or the next
   mutating operation commits them.
"""
import argparse
import hashlib
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ['tests/host/ext4_durable_tests.cpp', 'src/fs/ext4_fs.cpp', 'src/fs/ext4_journal.cpp',
           'src/fs/ext4_extent_tree.cpp', 'src/fs/ext4_htree.cpp', 'src/fs/ext4_page_cache.cpp', 'src/fs/ext4_inline.cpp',
           'src/fs/page_cache.cpp', 'src/memory/memory.cpp', 'src/memory/slab.cpp', 'src/memory/physical_map.cpp',
           'tests/host/ext4_realtime_model.cpp']
BASE = 'none,has_journal,extent,filetype,sparse_super,large_file'
PROFILES = {
    'csum-htree': BASE + ',metadata_csum,dir_index',
    'plain-journal': BASE + ',dir_index',
    'linux-like': BASE + ',metadata_csum,dir_index,flex_bg,resize_inode,dir_nlink,extra_isize,huge_file',
    # D11: 64-byte descriptors (64bit feature).
    'wide': BASE + ',metadata_csum,dir_index,flex_bg,resize_inode,dir_nlink,extra_isize,huge_file,64bit',
    # D11: uninit_bg crc16 descriptors without metadata_csum.
    'uninit': BASE + ',uninit_bg,dir_index,flex_bg,resize_inode,dir_nlink,extra_isize,huge_file',
    # D11: the mke2fs 1.47 ext4 default set, with orphan_file and EA blocks.
    'modern': BASE + ',ext_attr,resize_inode,dir_index,orphan_file,64bit,flex_bg,huge_file,dir_nlink,extra_isize,'
                     'metadata_csum',
    # D11: inline data on top of the default set.
    'inline': BASE + ',ext_attr,resize_inode,dir_index,orphan_file,64bit,flex_bg,huge_file,dir_nlink,extra_isize,'
                     'metadata_csum,inline_data',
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


def round_trip(app, tmp, block_size, profile, features, mode='batched', size='64M'):
    label = f'{profile}/{block_size}/{mode}' + ('' if size == '64M' else f'/{size}')
    image = tmp / f'rt-{profile}-{block_size}-{mode}-{size}.img'
    mkfs(image, block_size, features, size, 16384)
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
    # Replay a superblock whose saved feature word predates needs_recovery.
    with image.open('rb') as disk:
        disk.seek(1024)
        superblock = disk.read(1024)
    data.write_bytes(bytes((i * 7 + 3) % 251 for i in range(3 * 1024)) + superblock)
    script = tmp / 'journal.cmd'
    script.write_text(f'jo{" -c" if checksum else ""}\njw -b 6000,6001,6002,1 {data}\njw -r 6001\njc\n')
    run(['debugfs', '-w', '-f', script, image])
    assert 'needs_recovery' in run(['dumpe2fs', '-h', image]).stdout
    run([app, image, 'reject-ro'])
    run([app, image, 'recovery-reads'])
    theirs = tmp / f'replay-{label}-e2fsck.img'
    shutil.copy(image, theirs)
    result = run(['e2fsck', '-fy', theirs], check=False)
    assert result.returncode in (0, 1), result.stdout
    report = run([app, image, 'replay']).stdout
    assert 'replayed=2 blocks=3 revoked=1' in report, report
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


def crash(app, tmp, block_size, features, size, mode, tag=''):
    image = tmp / f'crash-{block_size}-{mode}{tag}.img'
    if tag in ('large', 'fragmented'):
        run(['mke2fs', '-q', '-t', 'ext4', '-b', block_size, '-g', 256, '-J', 'size=1',
             '-I', 256, '-O', features, '-E', 'lazy_itable_init=0,lazy_journal_init=0',
             '-m', 0, '-N', 2048, image, size])
    else:
        mkfs(image, block_size, features, size)
    work = tmp / f'crash-{block_size}-{mode}{tag}'
    work.mkdir()
    workload = tag if tag in ('mixed', 'large', 'fragmented') else 'crash'
    out = run([app, image, workload, work], mode=mode).stdout.strip().splitlines()
    if tag in ('large', 'fragmented'):
        restart = work / 'restart.img'
        assert 'orphans=1' in run([app, restart, 'replay']).stdout
        fsck_clean(restart, f'{tag} interrupted recovery')
        assert run([app, restart, 'tree']).stdout == run([app, work / 'cut.img', 'tree']).stdout
    if tag == 'large':
        first = int(debugfs(restart, 'bmap /large 0'))
        with restart.open('rb') as disk:
            disk.seek(first * 1024 + 100)
            assert disk.read(924) == bytes(924), 'discarded tail survived recovery'
        fsck_clean(work / 'close.img', 'last close behind another orphan')
        fsck_clean(work / 'reclaim.img', 'mount-time orphan release')
    print(f'{out[-1]} [{block_size}-byte blocks{" " + tag if tag else ""}; {out[0]}; {out[1]}]', flush=True)


def torn_super(app, tmp, block_size, profile, mode):
    label = f'{profile}-{block_size}-{mode}'
    image = tmp / f'torn-super-{label}.img'
    mkfs(image, block_size, PROFILES[profile], '8M')
    work = tmp / f'torn-super-{label}'
    work.mkdir()
    out = run([app, image, 'torn-super', work], mode=mode).stdout.strip()
    for survivor in sorted(work.glob('torn-*.img')):
        fsck_clean(survivor, f'torn superblock {label}')
    print(f'{out} [{label}]', flush=True)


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


def persistent(app, tmp, block_size, mode):
    # OK_SYS_SYNC_PERSISTENT on the durable writer: the image saved right
    # after the call, without an unmount or seal, must be clean and complete.
    image = tmp / f'persistent-{block_size}-{mode}.img'
    mkfs(image, block_size, PROFILES['csum-htree'], '16M')
    out = run([app, image, 'persistent'], mode=mode).stdout.strip()
    header = run(['dumpe2fs', '-h', image]).stdout
    assert 'needs_recovery' not in header and re.search(r'Journal start:\s+0\b', header), header
    fsck_clean(image, f'persistent {block_size} {mode}')
    dumped = run(['debugfs', '-R', 'stat /logs/current', image]).stdout
    assert re.search(r'Size: %d\b' % (int(block_size) * 2 + 77), dumped), dumped
    replacement = tmp / f'replacement-{block_size}-{mode}.img'
    mkfs(replacement, block_size, PROFILES['csum-htree'], '16M')
    run([app, replacement, 'synced-replacement'], mode=mode)
    cut = Path(str(replacement) + '.cut')
    header = run(['dumpe2fs', '-h', cut]).stdout
    assert 'needs_recovery' in header and re.search(r'Journal start:\s+0\b', header), header
    repaired = run(['e2fsck', '-fy', cut], check=False)
    assert repaired.returncode in (0, 1), repaired.stdout + repaired.stderr
    for recovered in (replacement, cut):
        fsck_clean(recovered, f'replaced open file {block_size} {mode}')
        assert debugfs(recovered, 'cat /logs/current') == 'new contents'
    refusals = []
    for variant, features in (('persistent-ro', PROFILES['csum-htree']),
                              ('persistent-legacy', 'none,extent,filetype,sparse_super,large_file')):
        other = tmp / f'{variant}-{block_size}-{mode}.img'
        mkfs(other, block_size, features, '16M')
        before = sha(other)
        refusals.append(run([app, other, variant], mode=mode).stdout.strip())
        assert sha(other) == before, f'{variant} changed the image'
    print(f'{out} [{block_size} {mode}]; e2fsck -fn clean, journal empty; ' + '; '.join(refusals), flush=True)


def age(app, tmp, mode):
    image = tmp / f'age-{mode}.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '16M')
    out = run([app, image, 'age'], mode=mode).stdout.strip()
    fsck_clean(image, f'age {mode}')
    print(f'{out} [{mode}]; e2fsck -fn clean', flush=True)


def reads(app, tmp, block_size, mode):
    # Reading alone does not commit: the access times wait for a commit.
    image = tmp / f'reads-{block_size}-{mode}.img'
    mkfs(image, block_size, PROFILES['csum-htree'], '16M')
    out = run([app, image, 'reads'], mode=mode).stdout.strip()
    fsck_clean(image, f'reads {block_size} {mode}')
    dumped = run(['debugfs', '-R', 'stat /read0', image]).stdout
    assert re.search(r'atime: 0x%08x' % (1700000000 + 250), dumped), dumped
    print(f'{out} [{block_size} {mode}]; e2fsck -fn clean, access times home', flush=True)


def attributes(app, tmp, block_size, profile):
    # Extended-attribute blocks (values too large for the inode) on a file,
    # a hard-linked file, a sparse file and a block symlink; the writer
    # mutates and releases them, e2fsck must stay silent and the kept
    # attribute must read back.
    label = f'attributes {profile}/{block_size}'
    image = tmp / f'ea-{profile}-{block_size}.img'
    mkfs(image, block_size, PROFILES[profile] + ',ext_attr', '64M', 16384)
    run([app, image, 'write'])
    value = tmp / 'ea-value.txt'
    value.write_text(''.join(chr(97 + (i * 7) % 26) for i in range(900)))
    for path in ('/big.bin', '/small.txt', '/sparse.bin', '/slow', '/many'):
        debugfs(image, f'ea_set -f {value} {path} user.blob', write=True)
    acl = re.search(r'File ACL: (\d+)', debugfs(image, 'stat /sparse.bin'))
    assert acl and int(acl[1]), 'debugfs did not place an EA block'
    fsck_clean(image, f'{label} after debugfs ea_set')
    run([app, image, 'verify'])
    out = run([app, image, 'attributes']).stdout.strip()
    fsck_clean(image, f'{label} after writer mutations')
    for path in ('/sparse-renamed.bin', '/many'):
        got = run(['debugfs', '-R', f'ea_get {path} user.blob', image]).stdout
        assert value.read_text() in got.replace('\n', ''), f'{label}: {path} lost its attribute'
    print(f'{out} [{profile}/{block_size}]; attributes kept, e2fsck -fn clean', flush=True)


def crc32c(crc, data):
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0x82F63B78 if crc & 1 else crc >> 1
    return crc


def put_orphans(image, block_size, inodes):
    debugfs(image, 'feature orphan_present', write=True)
    stat = debugfs(image, 'stat <12>')
    generation = int(re.search(r'Generation: (\d+)', stat)[1])
    physical = int(run(['debugfs', '-R', 'bmap <12> 0', image]).stdout.split()[0])
    size = int(block_size)
    raw = bytearray(Path(image).read_bytes())
    super_block = raw[1024:2048]
    seed = crc32c(0xffffffff, bytes(super_block[0x68:0x78]))
    seed = crc32c(crc32c(seed, (12).to_bytes(4, 'little')), generation.to_bytes(4, 'little'))
    block = bytearray(raw[physical * size:(physical + 1) * size])
    assert int.from_bytes(block[size - 8:size - 4], 'little') == 0x0b10ca04, 'orphan file block magic'
    for i, ino in enumerate(inodes):
        block[i * 4:i * 4 + 4] = ino.to_bytes(4, 'little')
    entries = (size - 8) // 4 * 4
    checksum = crc32c(crc32c(seed, physical.to_bytes(8, 'little')), bytes(block[:entries]))
    block[size - 4:size] = checksum.to_bytes(4, 'little')
    raw[physical * size:(physical + 1) * size] = block
    Path(image).write_bytes(bytes(raw))


def crowded_orphans(app, tmp):
    # Pick victims in distinct inode table blocks, all in one orphan-file block.
    image = tmp / 'crowded.img'
    mkfs(image, '1024', PROFILES['modern'], '16M', 2048)
    empty = tmp / 'empty'
    empty.touch()
    commands = tmp / 'orphans.cmd'
    commands.write_text(''.join(f'write {empty} item{i}\n' for i in range(400)))
    created = run(['debugfs', '-w', '-f', commands, image]).stdout
    victims = [int(ino) for ino in re.findall(r'Allocated inode: (\d+)', created)][::4]
    assert len(victims) == 100
    commands.write_text(''.join(f'unlink item{i * 4}\nsif <{ino}> links_count 0\n'
                                for i, ino in enumerate(victims)))
    run(['debugfs', '-w', '-f', commands, image])
    put_orphans(image, '1024', victims)
    assert 'orphans=100' in run([app, image, 'replay']).stdout
    fsck_clean(image, 'crowded orphan file')
    assert 'orphans=0' in run([app, image, 'replay']).stdout
    # A linked entry must finish shrinking to the stored size and keep its name.
    data = tmp / 'linked-data'
    data.write_bytes(b'x' * 4096)
    debugfs(image, f'write {data} linked', write=True)
    ino = int(re.search(r'Inode: (\d+)', debugfs(image, 'stat /linked'))[1])
    debugfs(image, 'sif /linked size 1024', write=True)
    put_orphans(image, '1024', [ino])
    assert 'orphans=1' in run([app, image, 'replay']).stdout
    assert debugfs(image, 'cat /linked') == 'x' * 1024
    fsck_clean(image, 'linked orphan-file truncate')
    print('PASS 100 victims in one orphan-file block and linked truncate, e2fsck -fn clean', flush=True)


def shorten_log(image, ring=116):
    # Leave 56 payload blocks plus descriptor and commit per half of the ring (1 KiB blocks).
    journal = int(debugfs(image, 'bmap <8> 0'))
    with image.open('r+b') as disk:
        disk.seek(journal * 1024 + 16)
        length = int.from_bytes(disk.read(4), 'big')
        disk.write((length - ring).to_bytes(4, 'big'))


def short_mappings(app, tmp):
    rng = random.Random(0x73686f72)
    data = tmp / 'mapped'
    for inline, minimum in ((False, 124), (True, 128)):
        image = tmp / f'mapping-{minimum}.img'
        mkfs(image, '1024', BASE + (',ext_attr,inline_data' if inline else ''), '8M')
        data.write_bytes(b'm' * (40 if inline else 4096))
        debugfs(image, f'write {data} mapped', write=True)
        rings = [116, minimum - 1, minimum, minimum + 1, rng.randrange(116, 131)]
        rng.shuffle(rings)
        for ring in rings:
            shorten_log(image, ring)
            run([app, image, 'short-mapping', int(ring >= minimum)], mode='batched')
            if ring == 124 and not inline:
                run([app, image, 'pressure-prefix'], mode='batched')
    print('PASS short rings, mapping admission and write-through fallback', flush=True)


def bounded(app, tmp):
    image = tmp / 'dense.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '128M')
    # One contiguous extent, so journal pressure cannot explain a split.
    debugfs(image, 'write /dev/null dense', write=True)
    debugfs(image, 'fallocate dense 0 25599', write=True)
    debugfs(image, 'sif dense size 104857600', write=True)
    print(run([app, image, 'bounded'], mode='batched').stdout.strip(), flush=True)
    fsck_clean(image, 'dense truncate')


def scattered(app, tmp):
    # A normal ring should reach the free budget on most steps.
    # A short log can run out of journal credits first.
    image = tmp / 'scattered.img'
    run(['mke2fs', '-q', '-t', 'ext4', '-b', '1024', '-g', '256', '-I', '256', '-O', BASE + ',flex_bg',
         '-m', '0', '-N', '512', '-E', 'lazy_itable_init=0,lazy_journal_init=0', image, '16M'])
    run([app, image, 'scatter'])
    short = tmp / 'scattered-short.img'
    shutil.copy(image, short)
    shorten_log(short)
    for path, commits in ((image, 4), (short, 1000)):
        print(run([app, path, 'gather', commits]).stdout.strip(), flush=True)
        fsck_clean(path, 'scattered truncate')


def foreign_orphans(app, tmp):
    # Recovery may ignore policy flags, but cannot retire unknown mappings.
    data = tmp / 'foreign-data'
    data.write_bytes(b'x' * 20000)
    for via_file in (False, True):
        image = tmp / f'noatime-unlinked-{via_file}.img'
        mkfs(image, '1024', PROFILES['modern'], '16M', 512)
        debugfs(image, f'write {data} victim', write=True)
        ino = int(re.search(r'Inode: (\d+)', debugfs(image, 'stat /victim'))[1])
        debugfs(image, 'sif /victim flags 0x80080', write=True)
        debugfs(image, 'unlink /victim', write=True)
        debugfs(image, f'sif <{ino}> links_count 0', write=True)
        if via_file:
            put_orphans(image, '1024', [ino])
        else:
            debugfs(image, f'ssv last_orphan {ino}', write=True)
        run([app, image, 'reject-ro'])
        assert 'orphans=1' in run([app, image, 'replay']).stdout
        assert 'orphans=0' in run([app, image, 'replay']).stdout
        fsck_clean(image, 'noatime last close')
    policy = {'nodump': 0x40, 'sync': 0x8, 'noatime': 0x80, 'immutable': 0x10,
              'append': 0x20, 'notail': 0x8000, 'project': 0x20000000}
    unsupported = {'block-mapped': 0, 'huge': 0x40000, 'verity': 0x100000,
                   'encrypted': 0x800, 'ea-inode': 0x200000, 'compressed': 0x4}
    for via_file in (False, True):
        for kind, flag in {**policy, **unsupported}.items():
            image = tmp / f'foreign-{kind}-{via_file}.img'
            mkfs(image, '1024', PROFILES['modern'], '16M', 512)
            if kind == 'block-mapped':
                debugfs(image, 'feature -extent', write=True)
            debugfs(image, f'write {data} linked', write=True)
            debugfs(image, 'feature extent', write=True)
            flags = 0x80000 | flag if flag else 0
            debugfs(image, f'sif /linked flags {flags:#x}', write=True)
            stat = debugfs(image, 'stat /linked')
            ino = int(re.search(r'Inode: (\d+)', stat)[1])
            assert f'Flags: {flags:#x}' in stat, stat
            if kind == 'block-mapped':
                assert '(IND)' in stat and 'Blockcount: 42' in stat, stat
            debugfs(image, 'sif /linked size 5000', write=True)
            if via_file:
                put_orphans(image, '1024', [ino])
            else:
                debugfs(image, f'ssv last_orphan {ino}', write=True)
            if kind in unsupported:
                assert 'plain extent inode' in run([app, image, 'reject']).stdout
                continue
            assert 'orphans=1' in run([app, image, 'replay']).stdout
            assert 'orphans=0' in run([app, image, 'replay']).stdout
            stat = debugfs(image, 'stat /linked')
            assert debugfs(image, 'cat /linked') == 'x' * 5000 and 'Links: 1' in stat, stat
            assert f'Flags: {flags:#x}' in stat and 'Blockcount: 10' in stat, stat
            fsck_clean(image, f'flagged truncate ({kind})')
    print('PASS orphan chain and file: policy flags preserved, unsupported layouts refused without writes', flush=True)


def orphan_file(app, tmp, block_size):
    # orphan_file (mke2fs 1.47): Linux's orphans live in the orphan file's
    # blocks. A file is unlinked by debugfs with its inode left at link count
    # zero and recorded in the orphan file (block checksum recomputed) with
    # orphan_present set, as a crash would leave it. The writer must reclaim
    # it like e2fsck -fy does and clear orphan_present.
    label = f'orphan-file/{block_size}'
    image = tmp / f'orphan-file-{block_size}.img'
    argv = ['mke2fs', '-q', '-t', 'ext4', '-b', block_size, '-I', '256', '-O', 'orphan_file',
            '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-m', '0', '-N', '16384', image, '64M']
    run(argv)
    run([app, image, 'write'])
    fsck_clean(image, f'{label} after write')
    ino = int(re.search(r'Inode: (\d+)', debugfs(image, 'stat /big.bin'))[1])
    debugfs(image, 'unlink /big.bin', write=True)
    debugfs(image, f'sif <{ino}> links_count 0', write=True)
    put_orphans(image, block_size, [ino])
    theirs = tmp / f'orphan-file-{block_size}.e2fsck.img'
    shutil.copy(image, theirs)
    result = run(['e2fsck', '-fy', theirs], check=False)
    assert result.returncode in (0, 1), result.stdout
    fsck_clean(theirs, f'{label} e2fsck-reclaimed')
    mine = run([app, image, 'tree']).stdout
    fsck_clean(image, f'{label} writer-reclaimed')
    assert 'orphan_present' not in run(['dumpe2fs', '-h', image]).stdout, 'orphan_present still set'
    if mine != run([app, theirs, 'tree']).stdout:
        raise SystemExit(f'FAIL {label}: writer and e2fsck reclaim different trees')
    print(f'PASS {label}: an orphan-file entry reclaimed like e2fsck -fy, orphan_present cleared, '
          'e2fsck -fn clean', flush=True)


def largedir(app, tmp, profile):
    # large_dir: 350000 31-byte names in one directory on 1 KiB blocks need a
    # second htree node level (debugfs: indirect levels 2).
    image = tmp / f'largedir-{profile}.img'
    mkfs(image, '1024', PROFILES[profile] + ',large_dir', '128M', 4096)
    out = run([app, image, 'largedir', '350000']).stdout.strip()
    levels = re.search(r'Indirect levels: (\d+)', debugfs(image, 'htree /huge'))
    assert levels and levels[1] == '2', f'largedir {profile}: no second node level'
    fsck_clean(image, f'largedir {profile}')
    print(f'{out} [{profile}/1024; indirect levels 2]; e2fsck -fn clean', flush=True)


def host_tree(top):
    # The writer's `tree` lines for a host directory (lost+found added).
    lines = ['d /lost+found links=2']

    def fnv(data):
        value = 1469598103934665603
        for byte in data:
            value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
        return value

    for path in sorted(Path(top).rglob('*')):
        name = '/' + str(path.relative_to(top))
        if path.is_symlink():
            target = os.readlink(path).encode()
            lines.append(f'l {name} size={len(target)} links=1 hash={fnv(target):016x}')
        elif path.is_dir():
            links = 2 + sum(1 for child in path.iterdir() if child.is_dir() and not child.is_symlink())
            lines.append(f'd {name} links={links}')
        else:
            data = path.read_bytes()
            lines.append(f'f {name} size={len(data)} links={os.stat(path).st_nlink} hash={fnv(data):016x}')
    return sorted(lines)


def inline_zero(app, tmp):
    image = tmp / 'inline-zero.img'
    mkfs(image, '1024', PROFILES['csum-htree'] + ',inline_data,ext_attr,extra_isize', '8M')
    data = tmp / 'tiny'
    data.write_bytes(b't' * 40)
    debugfs(image, f'write {data} tiny', write=True)
    debugfs(image, 'ea_set /tiny user.keep preserved', write=True)
    assert 'Flags: 0x10000000' in debugfs(image, 'stat /tiny')
    run([app, image, 'inline-zero'])
    assert 'Flags: 0x80000' in debugfs(image, 'stat /tiny')
    assert 'preserved' in debugfs(image, 'ea_get /tiny user.keep')
    fsck_clean(image, 'inline truncate on a full volume')
    print('PASS inline truncate to zero without a free block, user attribute preserved', flush=True)


def inline_data(app, tmp, block_size):
    # inline_data: mke2fs -d lays small files and directories out inline (in
    # i_block and system.data). The writer must read them exactly, then
    # convert each one it changes; the same steps applied to the host tree
    # give the expected result.
    label = f'inline-data/{block_size}'
    top = tmp / f'inline-tree-{block_size}'
    for d in ('sub/deeper', 'empty', 'mixed', 'gone'):
        (top / d).mkdir(parents=True)
    (top / 'a.txt').write_text('tiny')
    (top / 'b.txt').write_text('m' * 100)
    (top / 'sub/c.txt').write_text('c' * 59)
    (top / 'big.bin').write_text('B' * 5000)
    (top / 'sub/deeper/d').write_text('x')
    for i in (1, 2, 3):
        (top / f'mixed/f{i}').write_text(f'f{i}')
    os.symlink('a.txt', top / 'link')
    # A second in-inode attribute beside system.data must survive conversion.
    try:
        os.setxattr(top / 'a.txt', 'user.keep', b'kept-value')
        kept = True
    except OSError:
        kept = False
    image = tmp / f'inline-{block_size}.img'
    run(['mke2fs', '-q', '-t', 'ext4', '-b', block_size, '-I', '256', '-O', 'inline_data,orphan_file',
         '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-N', '1024', '-d', top, image, '32M'])
    inline = re.search(r'Flags: (0x[0-9a-f]+)', debugfs(image, 'stat /mixed'))
    assert inline and int(inline[1], 16) & 0x10000000, f'{label}: mke2fs made no inline directory'
    fsck_clean(image, f'{label} as made')
    mine = sorted(l for l in run([app, image, 'tree']).stdout.splitlines() if l[:2] in ('d ', 'f ', 'l '))
    if mine != host_tree(top):
        raise SystemExit(f'FAIL {label}: the writer reads a different tree than mke2fs -d stored')
    after = sorted(l for l in run([app, image, 'inline']).stdout.splitlines() if l[:2] in ('d ', 'f ', 'l '))
    fsck_clean(image, f'{label} after conversions')
    if kept:
        got = run(['debugfs', '-R', 'ea_get /a.txt user.keep', image]).stdout
        assert 'kept-value' in got, f'{label}: an in-inode attribute was lost in conversion'
    with open(top / 'a.txt', 'a') as stream:
        stream.write('+more')
    data = bytearray((top / 'b.txt').read_bytes())
    data[10:11] = b'X'
    (top / 'b.txt').write_bytes(bytes(data))
    with open(top / 'sub/c.txt', 'r+') as stream:
        stream.truncate(10)
    (top / 'mixed/f4').write_text('four')
    (top / 'mixed/f1').unlink()
    (top / 'mixed/f2').unlink()
    os.rename(top / 'sub/deeper', top / 'empty/deeper')
    (top / 'gone').rmdir()
    if after != host_tree(top):
        raise SystemExit(f'FAIL {label}: converted tree differs from the host steps')
    print(f'PASS {label}: {len(mine)} nodes read inline, files and directories converted on change, '
          'e2fsck -fn clean', flush=True)


def interleave(app, tmp, mode):
    # The OS SMP stress probe's file cycle, six workers interleaved one step
    # at a time (the order a busy multi-process guest produces).
    image = tmp / f'interleave-{mode}.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '64M', 4096)
    out = run([app, image, 'interleave'], mode=mode).stdout.strip()
    fsck_clean(image, f'interleave {mode}')
    print(f'{out} [{mode}]; e2fsck -fn clean', flush=True)


def defaults(app, tmp):
    # mke2fs -t ext4 with this host's defaults (64bit, metadata_csum,
    # flex_bg, ...) plus orphan_file, as the pinned e2fsprogs 1.47.2 makes it.
    image = tmp / 'defaults.img'
    run(['mke2fs', '-q', '-t', 'ext4', '-O', 'orphan_file', '-E', 'lazy_itable_init=0,lazy_journal_init=0',
         '-N', '16384', image, '64M'])
    out = run([app, image, 'write']).stdout.strip().splitlines()[-1]
    fsck_clean(image, 'mke2fs defaults after write')
    run([app, image, 'verify'])
    features = re.search(r'Filesystem features:\s+(.*)', run(['dumpe2fs', '-h', image]).stdout)[1]
    print(f'PASS mke2fs defaults round trip: {out}; e2fsck -fn clean [{features}]', flush=True)


def refusals(app, tmp):
    unsupported = tmp / 'bigalloc.img'
    run(['mke2fs', '-q', '-t', 'ext4', '-O', 'bigalloc', '-C', '16384', unsupported, '64M'])
    print(run([app, unsupported, 'reject']).stdout.strip() + ' [bigalloc]', flush=True)
    bad = tmp / 'bad-csum.img'
    mkfs(bad, '1024', PROFILES['csum-htree'], '8M')
    raw = bytearray(bad.read_bytes())
    raw[1024 + 0x78] ^= 0x5a  # s_volume_name, outside the checksum field
    bad.write_bytes(raw)
    print(run([app, bad, 'reject']).stdout.strip() + ' [corrupt superblock checksum]', flush=True)


def check_inline_frame(report):
    # GCC lists the function and any local lambdas separately.
    for line in report.read_text().splitlines():
        name, size, *_ = line.split('\t')
        if 'Ext4FileSystem::extent_insert(' in name and 'lambda' not in name:
            assert int(size) < 4096, f'inline append reserves tree scratch: {line}'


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
    print(run([sys.executable, '-B', ROOT / 'scripts/make_ext4_durable_fixture.py', '--check',
               '--cxx', args.cxx]).stdout.strip(), flush=True)
    app = tmp / 'ext4-durable-test'
    flags = ['-std=c++23', '-O1' if args.sanitize else '-O2', '-g', '-Wall', '-Wextra', '-Wpedantic', '-Werror',
             '-DOK_ARCH_TARGET_X86_64', '-DOK_HOSTED_LOCK_MODEL', '-DOK_HOST_PATH_METRICS', '-I' + str(ROOT / 'include')]
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    else:
        flags += ['-fstack-usage']
    run([args.cxx, *flags, *(ROOT / s for s in SOURCES), '-o', app], cwd=tmp)
    for report in tmp.glob('*ext4_extent_tree*.su'):
        check_inline_frame(report)
    print(f'compiled {app.name} ({"sanitized" if args.sanitize else "optimised"})', flush=True)
    for block_size in ('1024', '4096'):
        image = tmp / f'ranges-{block_size}.img'
        mkfs(image, block_size, PROFILES['csum-htree'], '16M')
        print(run([app, image, 'ranges'], mode='batched').stdout.strip(), flush=True)
        fsck_clean(image, 'file ranges after commit replay')
    work = tmp / 'storage-work.img'
    mkfs(work, '4096', PROFILES['csum-htree'], '32M', 16384)
    print(run([app, work, 'directory-work'], mode='batched').stdout.strip(), flush=True)
    fsck_clean(work, '10k directory')
    image = tmp / 'reservations.img'
    mkfs(image, '1024', PROFILES['csum-htree'], '8M')
    print(run([app, image, 'queued'], mode='batched').stdout.strip(), flush=True)
    run([app, image, 'reuse'], mode='batched')
    run([app, image, 'prefix'], mode='batched')
    run([app, image, 'late'], mode='batched')
    run([app, image, 'handoff'], mode='batched')
    run([app, image, 'reservations'], mode='batched')
    fsck_clean(image, 'journal reservations')
    image = tmp / 'short-log.img'
    mkfs(image, '1024', BASE, '8M')
    shorten_log(image)
    run([app, image, 'short-log'], mode='batched')
    print('PASS journal pressure and pre-mutation short-log refusal', flush=True)
    short_mappings(app, tmp)
    bounded(app, tmp)
    scattered(app, tmp)
    for tag, mode in (('large', 'batched'), ('fragmented', 'nocache')):
        crash(app, tmp, '1024', PROFILES['csum-htree'] + ',64bit', '32M', mode, tag)
    image = tmp / 'append.img'
    mkfs(image, '4096', PROFILES['csum-htree'], '8M')
    print(run([app, image, 'append'], mode='batched').stdout.strip(), flush=True)
    fsck_clean(image, 'append batches')
    sizes = ['1024', '4096'] if args.quick else ['1024', '2048', '4096']
    for block_size in sizes:
        crash(app, tmp, block_size, PROFILES['csum-htree'], '8M', 'batched', 'mixed')
        for profile, features in PROFILES.items():
            if args.quick and profile == 'plain-journal' and block_size != '1024':
                continue
            round_trip(app, tmp, block_size, profile, features)
    automatic = tmp / 'automatic.img'
    mkfs(automatic, '4096', PROFILES['csum-htree'], '8M')
    print(run([app, automatic, 'install-work'], mode='batched').stdout.strip(), flush=True)
    print(run([app, automatic, 'metadata-work'], mode='batched').stdout.strip(), flush=True)
    print(run([app, automatic, 'queued'], mode='batched').stdout.strip(), flush=True)
    print(run([app, automatic, 'automatic'], mode='batched').stdout.strip(), flush=True)
    # D11: more than 32 groups (1 KiB blocks, 300 MiB: 39 groups, a
    # multi-block descriptor table), with 32- and 64-byte descriptors.
    for profile in ('linux-like', 'wide', 'uninit'):
        round_trip(app, tmp, '1024', profile, PROFILES[profile], size='300M')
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
    crash(app, tmp, '1024', PROFILES['wide'], '4M', 'batched', 'wide')
    crash(app, tmp, '1024', PROFILES['uninit'], '4M', 'batched', 'uninit')
    if not args.quick:
        for mode in ('batched', 'per-op'):
            crash(app, tmp, '4096', PROFILES['linux-like'], '8M', mode)
    for block_size, profile in (('1024', 'csum-htree'), ('4096', 'modern')):
        torn_super(app, tmp, block_size, profile, 'batched')
    for mode in ('batched', 'nocache', 'per-op'):
        enospc(app, tmp, '1024', mode)
    for mode in ('batched', 'per-op'):
        freeze(app, tmp, mode)
    for mode in ('batched', 'nocache'):
        age(app, tmp, mode)
    for block_size in ('4096', '1024'):
        for mode in ('batched', 'nocache', 'per-op'):
            reads(app, tmp, block_size, mode)
    for block_size in ('1024', '4096'):
        for mode in ('batched', 'nocache', 'per-op'):
            persistent(app, tmp, block_size, mode)
    for block_size, profile in (('4096', 'csum-htree'), ('1024', 'wide'), ('4096', 'uninit')):
        attributes(app, tmp, block_size, profile)
    crowded_orphans(app, tmp)
    inline_zero(app, tmp)
    foreign_orphans(app, tmp)
    for block_size in ('4096', '1024'):
        orphan_file(app, tmp, block_size)
    for profile in ('csum-htree', 'plain-journal'):
        largedir(app, tmp, profile)
    for block_size in ('4096', '1024'):
        inline_data(app, tmp, block_size)
    for mode in ('batched', 'nocache', 'per-op'):
        interleave(app, tmp, mode)
    defaults(app, tmp)
    refusals(app, tmp)
    print('PASS hosted durable ext4 lanes (scope=model; no guest or hardware)', flush=True)


if __name__ == '__main__':
    main()

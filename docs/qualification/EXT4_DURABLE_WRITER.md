# Durable ext4 writer (WT2.4 `feat/storage-durable`)

`Ext4FileSystem` admits two profiles. A volume without `has_journal` keeps the
bounded legacy writer byte for byte (its tests are unchanged). A volume with an
internal journal selects the **durable** profile, which is now the default
journalled writer: VFS operations collect in a running JBD2 transaction
(ordered mode) that commits in batches, and file data can be written back
through the kernel page cache. `Ext4FileSystem::durable_report()` exposes the
selected profile, recovery work, commits, batching and write-back counters.
It returns the snapshot published at the last operation or checkpoint step,
including while a later operation waits for the disk.

Code: `src/fs/ext4_fs.cpp` (profile selection, I/O paths, directory walks),
`src/fs/ext4_journal.cpp` (admission, transactions, batching and undo,
recovery, group accounting, orphan list), `src/fs/ext4_extent_tree.cpp`,
`src/fs/ext4_htree.cpp`, `src/fs/ext4_page_cache.cpp` (write-back) and the
private headers `src/fs/ext4/{checksum,htree_hash,dirent}.hpp`.

## Slice plan

| Slice | Content | State |
| --- | --- | --- |
| D1 | `metadata_csum` read and write: superblock, group descriptors, block/inode bitmaps, inodes (lo/hi), extent blocks, directory leaf tails, htree `dx_tail`; `csum_seed` | landed |
| D2 | JBD2 ordered-mode transactions, resumable checkpoint, needs_recovery handling, journal checksum v3 (upgraded on first commit like Linux) or none | landed |
| D3 | Mount-time recovery of any committed log: descriptor/commit/revoke records, 32/64-bit tags, escapes, checksum v3 or none, ring wrap; foreign (debugfs/Linux) journals | landed |
| D4 | Orphan list (`s_last_orphan`/`i_dtime`): unlink of an open inode survives a crash; mount reclaims it | landed |
| D5 | Extent tree growth to depth 3 (root grow, leaf/index split, append siblings), truncation that frees emptied tree blocks and collapses a one-child root | landed |
| D6 | htree directories: linear-to-htree conversion at the first overflow, hashed insert with leaf split and collision bit, index-node level, node split, hashed lookup; legacy/half-MD4/TEA, signed and unsigned | landed |
| D7 | Symbolic links (fast and one-block) on the durable profile; uninitialised block/inode groups, `itable_unused`, `flex_bg`, `resize_inode`, `dir_nlink`, `extra_isize`, `huge_file`, `ext_attr` (no EA blocks) | landed |
| D8 | Power-cut replay matrix: hosted with four survival policies and e2fsck; debug-kernel test point on ten profiles | landed |
| D9 | Write-back of file data through per-node `fs::FilePageCache` pages (`Ext4MountOptions::page_memory`; the kernel offers its allocator through `fs::storage_page_memory()`) | landed |
| D10 | Batched transactions: a running transaction collects operations and commits on sync/fsync, after `batch_operations` (256 by default) mutating operations, `batch_seconds` (5) of age (D12), on journal, dirty-page or free-block pressure; a failed operation is undone inside the batch | landed |
| D10b | Clean seal: `freeze_clean()` (commit, write back, empty journal, clear needs_recovery, refuse writes), refused while a `retain_root()` reference (owned mount) is held; the OS shutdown seal freezes its borrowed durable root in place, since the borrowed `/dev` beneath it rules out an owned-mount inventory. Proven in guests on ten profiles by `service-ctl halt` (OS `test_durable_ext4.py`) | landed |
| D11 | Format breadth: 64-byte descriptors (`64bit`), up to 1024 groups, `uninit_bg` crc16 descriptors, EA blocks (preserved, released by refcount), `orphan_file`, `largedir`, `inline_data` (read; converted to extents on change) | landed |
| D12 | The main loop starts an age check through `commit_due(now_ns)` at most once a second and polls a pending checkpoint on each pass. A failure during normal housekeeping is reported once (`OK_STORAGE_HOUSEKEEPING failed=`) and drops the hook. | landed |
| D13 | Access updates leave the mutation count and batch age alone. They go home at commit, explicit sync, clean seal or journal pressure. The optional relative-time policy also expires pending access updates after one day. | landed |

OS side (`fix/mkfs-e2fsprogs`): e2fsprogs 1.47.2 host build, the journalled
`rootfs-ext4` default with `rootfs-ext4-legacy` kept, boot routing of
journalled disks to this writer. See the OS `docs/STORAGE.md`.

## Admission (durable profile)

- compat: `has_journal` (required), `ext_attr`, `resize_inode`, `dir_index`,
  `orphan_file`.
- incompat: `filetype` and `extents` (required), `recover`, `64bit`,
  `flex_bg`, `csum_seed`, `largedir`, `inline_data` (with 256-byte inodes).
  Refused: `meta_bg`, `mmp`, `encrypt`, `casefold`, external journals and
  everything else.
- ro_compat: `sparse_super`, `large_file`, `huge_file`, `gdt_csum`
  (uninit_bg), `dir_nlink`, `extra_isize`, `metadata_csum`, `orphan_present`.
  Refused: `bigalloc`, `quota`, `project` and the rest.
- Linux creator OS, dynamic revision, 32-byte descriptors or 64-byte ones
  with `64bit` (every high half zero: below 2^32 blocks), at most 1024 groups
  (the descriptor table may span blocks), internal journal inode 8 mapped by
  at most eight extents (depth 0 or 1), JBD2 v2 superblock with only
  `revoke`, `64bit` and `checksum v3`.
- Extended-attribute blocks are preserved: a file, directory or symlink with
  one is written, renamed and truncated with the block untouched; releasing
  the inode drops one `h_refcount` (checksum updated) and frees the block at
  zero. In-inode attributes are kept as they are. Attributes are not exposed
  through the VFS.
- `orphan_file`: entries Linux left in the orphan file are reclaimed at a
  writable mount (block checksums verified and rewritten) and
  `orphan_present` is cleared; the writer keeps its own orphans on the
  classic `s_last_orphan` list, which Linux and e2fsck also process.
- `largedir`: lookups and insertion handle two htree node levels; a full root
  over one node level gains the second level, and a full middle node splits
  into the root. Directories stay below 4 GiB.
- `inline_data`: an inline file's bytes (i_block, then the in-inode
  `system.data` value) are read directly; an inline directory is read as one
  synthesized block (`.`, `..`, its records). The first change to an inline
  inode's data (a write, a truncate, an insert or removal in a directory, a
  moved directory's `..`) converts it to an extent inode. Truncation to
  zero builds an empty extent root without allocating a data block.
  The `system.data` entry leaves the in-inode
  attribute area (other in-inode attributes keep their bytes and hashes) and
  the flag is cleared. Metadata changes (mode, owner, times, links) keep the
  inode inline. Inline symlinks are refused. The writer never creates inline
  inodes.
- Checksums are verified on read: superblock and descriptors at mount, inodes
  on every read, extent blocks along a mapping, directory leaves and index
  blocks on every directory read. A mismatch is an I/O error, not a repair.

`mke2fs -t ext4` defaults of e2fsprogs 1.47 (`64bit`, `orphan_file`,
`metadata_csum`, `flex_bg`, `ext_attr`, ...) are admitted, and so is
`inline_data`.

## Transaction protocol

Metadata writes go to a bounded in-memory transaction (96 blocks); reads see
it. The transaction spans operations (a batch). Each operation or consistent
step reserves its [worst-case payload](../modules/ext4-storage.md#durable-journal-reservations)
before staging. Admission accounts for descriptors, the commit record and
the 40 undo images, checkpointing the preceding batch if necessary. Failure
within a step restores earlier staged images and drops the blocks it added.
A write keeps the pages it completed before a failing page (a short write).
When a batch is due (see D10) it commits:

1. Write newly allocated data home, then write the journal superblock
   (`s_start` = this transaction, `s_sequence`). Set and flush `needs_recovery`
   on the home superblock if it is clear. Write the log payloads and
   descriptors and **FLUSH**.
2. Write the commit block (checksum v3 when enabled) and **FLUSH**.
3. Write every staged block home, complete the overwrite pass and **FLUSH**.

Because the checkpoint completes before the next transaction starts, and every
commit first moves `s_start` to itself, at most the newest committed
transaction is replayable. A block freed by the batch is not reallocated until
the batch is on disk. Only after a free does the allocator need to consult
committed ownership for a staged bitmap. A block both
allocated and freed inside the batch may be reused at once, and its staged
image is dropped so it never reaches the home block again. Revoke records are
never needed for this writer's own log. When only blocks freed by the batch
could satisfy an allocation, the batch commits first. Long writes commit their
prefix at a page or block boundary instead of overflowing the transaction.
When a shrink retains part of a mapped block, the writer zeros the discarded
bytes in a journal image of that block and commits it with the shorter inode.
This keeps the old bytes intact until commit. The checkpoint completes before
another write can reuse the block, so an append at the new end needs no
extra I/O. A hole at the new end needs no block.

Shrinks and detached-inode cleanup reserve 56 slots initially and up to
96 on later steps when the ring can hold two such transactions. If the
right-to-left walk must stop, the first commit records the shorter size
and a classic orphan link along with the tail and the first frees. Open
unlinked files already have a link. Subsequent commits update the tree and
allocation accounting while leaving the orphan reachable. The final step
removes the link for a named file or retires the inode on last close.
A captured shrink limits each walk to 4096 frees plus tree unwind while
it can yield between walks. A synchronous drain keeps the journal limits
alone. A captured caller can also suspend between device operations. The mount owns
the inode number and the frozen transaction until the home flush. A
helper can then reserve the next step from the committed inode, even if
the initiating thread is exiting.

## File data: write-back and ordering

Write-back requires `page_memory` and space for the full page reservation
in an empty journal, including any inline conversion. Otherwise the mount
uses write-through and refuses shared disk mappings.
With write-back, each regular file's 4 KiB pages are cached in kernel
frames charged to the mount (`cache_pages`, 1024 by default). A page is filled
from disk when it enters the cache. A failed fill evicts the file's clean
pages, including the incomplete frame. After an I/O failure, reads return
EIO even with the default timestamp policy and a responsive device.

A write allocates or reserves its blocks in the batch and dirties the
file pages. The writer can [defer placement](../modules/ext4-storage.md#durable-allocation-and-ordered-data)
for a group of empty files on a 4 KiB volume. It places every promised
extent before ordered data goes home. The checkpoint retains the last
group's home bitmap across waits. A completed ordered write sets a bit
for each submitted block and leaves the page dirty. After the commit
barrier and home metadata writes, the overwrite pass skips those blocks
and writes any remaining blocks on the same page. A new dirty mark
clears the mask.
[Split checkpoints](../modules/ext4-storage.md#split-checkpoints-on-a-durable-mount)
can suspend a captured write during either pass. With nothing staged, sync
and fsync write pages home directly. Housekeeping starts write-back
before the page budget fills. A writer can help reclaim clean pages and
drain dirty data before retrying a cache allocation. A truncation commits dirty pages before
it drops pages. Without `page_memory` data is written through; an overwrite of
a committed block then commits the batch first, for the same guarantee.

Locking (smp-scaling, `docs/modules/locking.md`): every node operation of
the durable writer, the batch, the undo record, the journal, the page caches
and their account, runs inside the filesystem's `fs_provider` gate (rank 19,
class B, so a holder may wait for the disk). The caches' frames and slab
entries come from the kernel allocators under their `frame` and `slab` locks
(class A, taken after the gate). So `concurrent_io()` is true with
write-back as well, and free file I/O reaches the writer without the BKL.
The outer `mapped_file` gate (18) covers the transfer between native and
storage pages. A captured writer updates mapped frames before suspending.
The [mapping tests](../modules/ext4-storage.md#mapped-file-io) exercise
the checkpoint and the retry of a joining file operation together.
The storage housekeeping driver runs in CPU 0's main loop outside the BKL
(inside it on the `smp_unlocked=n` arm) and enters the gate through
`commit_due()`. At the committed shutdown boundary CPU 0 stops the hook
and finishes its pending checkpoint before revalidating storage. A drain
failure reaches the shutdown coordinator. `freeze_clean()` runs in the
shutdown seal under the BKL with every other CPU stopped, and takes the
gate after it.

A failed write-back quarantines the mount. Barriers and subsequent I/O
fail. A counted write still reports its prefix from earlier successful
checkpoints, including those forced by reclaim or reservations. Unwritten
dirty data can be lost. The last committed transaction remains recoverable.

## Durability points

An operation that returns success is durable once its batch commits: on sync
or fsync of any file (the whole batch), on `freeze_clean()`, after
`batch_operations` mutating operations, on age or on pressure. The age
check starts a commit once the batch reaches `batch_seconds` on the
housekeeping clock. Without a housekeeping driver only size, pressure
and sync commit. A crash can lose the uncommitted batch. Recovery finishes
an interrupted shrink at its committed target size. `batch_operations = 1`
commits each mutation before return, including all steps of a large shrink.

`sync` (and `fsync`) writes pages home, commits and writes `s_start = 0`.
It clears `needs_recovery` unless a detached inode remains or shutdown
has already recorded mapped data loss. `OK_SYS_SYNC_PERSISTENT` (`Ext4Node::sync_persistent`) is
that same barrier on a writable durable volume, on any regular file or
directory node: it returns only after the checked commit, checkpoint, empty
log and final device FLUSH, so nothing it covers is written after its last
FLUSH. A read-only durable mount and the non-journalled writer refuse it with
EOPNOTSUPP without a write (`fs::Node::sync_persistent`: an ordinary sync is
never turned into persistent-storage admission). `freeze_clean()` does the same once no root lease or
detached inode reference remains and then refuses writes. If shutdown gives up mapped data for lack of
space or an unsupported write, ext4 flushes `needs_recovery` before the
pages are dropped. The shutdown seal leaves that flag set
([mapped file I/O](../modules/ext4-storage.md#mapped-file-io)). Mount replays when `needs_recovery` is set (writable mounts only;
a read-only mount refuses), wipes a stale log otherwise, then reclaims the
classic chain and orphan file. If replay completes and cleanup fails,
read-only admission checks the classic orphan head and `orphan_present`
even with `needs_recovery` clear. Either requires a writable retry.
Each entry remains discoverable through all cleanup commits.
Linked regular files retain their prefix through the last
partial block. Unlinked inodes lose all mappings and their inode allocation.
An orphan-file slot is cleared and resealed in its victim's final transaction.

Assumption: a 512-byte sector is written whole. Every write after the last
FLUSH may be lost or reordered, and the newest one may be torn at sector
granularity (the hosted matrix models exactly these cases). That includes the
1 KiB primary superblock, whose [repair](../modules/ext4-storage.md#torn-primary-superblock)
runs at a writable mount.

## Evidence lanes

Kept separate; none of them is physical power loss on hardware.

- Persistent sync (`scripts/test_ext4_durable.py`, lane 6, 1 KiB and 4 KiB
  blocks, all three batching policies): with a batch open the call on a file
  and its directory leaves no staged block or dirty page, the device log ends
  in a FLUSH (a "flushed only" cut taken right after the call loses nothing),
  a repeated call still flushes, and the image saved without an unmount is
  clean (`e2fsck -fn`), has an empty journal and the file's full size.
  When rename replaces an open file, the directory barrier leaves an empty
  log and a recovery marker for the orphan. The writer and `e2fsck` each
  recover the replacement from the image at the barrier. On the live
  mount, sync after last close clears the marker.
  Read-only durable and non-journalled volumes refuse without a write.

- **Hosted model** (`scripts/test_ext4_durable.py`, `tests/host/ext4_durable_tests.cpp`):
  - Round trip on 1/2/4 KiB blocks × three feature profiles: mke2fs image,
    writer workload (files, extent trees to depth 2, htree with an index-node
    level, symlinks, links, renames, an open-unlinked orphan, uninitialised
    group initialisation), `e2fsck -fn` with no message at all, debugfs htree
    and extent dumps, read-only verification without a write, debugfs writes,
    `e2fsck -fyD` re-indexing, then the writer extends e2fsprogs-built indexes.
  - Foreign replay: debugfs `jo/jw/jc` transactions (checksum v3 and none, with a
    revoke) are refused read-only, replayed writable, and the replayed blocks
    equal e2fsck's own replay. A one-shot error at each recovery read
    must preserve the log and marker, even when replay writes the primary
    superblock. A second mount must reproduce the fault-free image.
  - Own log, independent recovery: images cut right after a commit FLUSH are
    recovered by the writer and by `e2fsck -fy`; both trees agree, both clean.
  - Power-cut matrix: every device operation of the workload is a cut point
    with four policies (flushed only, all issued, a reordered subset, a torn
    newest write); every recovery must equal the tree at a step boundary no
    older than the last batch that had committed, and pass `e2fsck -fn`. It
    runs batched with write-back, batched written through, and per operation;
    the workload includes syncs, an fsync, an overwrite and a truncate followed
    by an extension past the partial block. The write-back lane also includes
    a batch closed by a captured write with delayed submissions.
    A second batched trace fills a nearly full volume with a stream of
    appends, an overwrite and a truncate,
    exercises ENOSPC, undo and reuse, and checks every surviving image after
    replay against the reference tree and with `e2fsck -fn`. It also syncs
    an unaligned shrink and appends zeros at exactly that end. Even a cut
    between the append commit and overwrite must hide the discarded bytes.
  - With 52 inode table blocks staged, shrink a 26 MiB file to 100 bytes
    and a fragmented 16 MiB file to a block boundary on 256-block groups.
    Delay submissions, finish one shrink through a joining ticket and
    drain the other on cancellation. Recover every barrier and seeded
    samples between them, cut recovery
    again after a commit and check the tree, tail and `e2fsck -fn`. Check
    last close behind another orphan, mount cleanup, 100 victims in one
    orphan-file block, a linked orphan-file entry and short-log refusal.
    Check both orphan formats with policy flags such as nodump, sync
    and noatime. Refuse indirect mappings, huge-file units, verity,
    encryption, EA inodes and compression without writes.
    Shrink a contiguous 100 MiB extent in seven yielding commits or with
    one more commit when stat drains the first parked step. Shrink 9,000 scattered
    blocks in at most four commits on the normal ring and repeat on a
    116-block ring with smaller steps.
  - With the test limit set to 32 operations, two steady batches of 32 aligned 4 KiB appends in one initialized group
    with inline extents each issue 9 reads, 43 writes and 3 flushes. The
    recorder checks each data address and injects an ordered write failure
    in a separate transaction to check quarantine. After sync, the first
    one-byte append reads the inode table at most twice. The size lookup
    fills the clean cache for the write, and saving the inode can reread
    the table. The next 30 appends use staged metadata and the cached
    page. The 32nd commits, reading both superblocks. The batch issues
    seven writes and four flushes.
  - A captured batch of 32 fresh 4 KiB pages has 35 waits and 38 submitted
    operations. Its trace and image match synchronous execution. A separate
    one-page batch injects errors at every device operation.
  - ENOSPC inside a batch: the failing write is undone, the batch's earlier
    operations and completed pages stay, freed blocks become reusable after a
    forced commit; `e2fsck -fn` clean afterwards. With one free block, a
    fifth disjoint extent fails with `no_space` when tree growth needs
    another block. The data block remains available for reuse.
  - A root reference or an open unlinked inode prevents `freeze_clean()`.
    The latter status identifies the held inode, reference count and name
    even after last close. After a successful retry the journal is empty,
    the recovery marker is clear and the sealed mount refuses writes.
  - Age (D12): through the housekeeping hook, an idle batch stays staged
    before 5 s and commits after; an overwrite with nothing staged goes home;
    a failing hook is reported once and dropped.
  - D11 format breadth: round trips on every profile including `wide`
    (64bit), `uninit` (uninit_bg) and `modern` (the mke2fs 1.47 default set
    with `orphan_file`), more than 32 groups (1 KiB blocks, 300 MiB) with 32-
    and 64-byte descriptors, power-cut matrices on `wide` and `uninit`, EA
    blocks set by debugfs kept and released, an orphan-file entry reclaimed
    like `e2fsck -fy`, a `largedir` directory of 350000 names reaching two
    node levels, a mke2fs-defaults round trip, and an `inline_data` tree laid
    out by `mke2fs -d` read exactly and converted on change (writes,
    truncation, directory inserts and removals, a moved directory, rmdir),
    compared with the same steps on the host tree.
  - Refusals without a single write: `bigalloc`, a corrupted superblock
    checksum.
- **Linux round trip** (`scripts/test_ext4_linux_roundtrip.py`,
  `tests/linux/ext4_roundtrip_init.c`): a Debian bookworm kernel
  (`linux-image-6.1.0-50-amd64` 6.1.176-1, package pinned by URL and the
  SHA-256 of the bookworm Packages index; vmlinuz and the 13 modules it needs
  recorded in `manifest.json` and re-checked each run) boots only inside QEMU
  (TCG, no network) with a generated initramfs. Per profile (csum-htree on
  4 KiB and 1 KiB, plain-journal on 4 KiB, wide (64bit) on 1 KiB with 39
  groups, uninit (uninit_bg), modern (mke2fs defaults with orphan_file) and
  inline (modern plus inline_data) on 4 KiB): Linux mounts the writer's image
  and must list the same tree (contents hashed), writes (delayed allocation,
  a fragmented file, an indexed directory, fast and block symlinks, links,
  renames, unlinks, truncation) and unmounts; the writer must list Linux's
  tree exactly, extends its indexed directory, and Linux must list that back.
  On inline, Linux stores its small files and a small directory inline; the
  writer converts some of them (append, insert, removal) and Linux reads the
  result back. On profiles with `ext_attr`, Linux gives two files one shared EA block
  (`h_refcount` 2); the writer removes one and grows the other, and Linux
  must still read the attribute. Then Linux holds an open, unlinked file
  (an orphan, in the orphan file on `modern`), creates files with a sync
  every ten and QEMU is killed: the image
  needs recovery, the writer's replay and `e2fsck -fy`'s replay must give the
  same tree with every synced file, and Linux must read the writer's replay
  back. `e2fsck -fn` is silent after every step. The guest clock runs two
  minutes behind (superblock times must not be in the future). The writer
  recomputes the superblock free counts from the group descriptors at a
  writable mount, as Linux does, because Linux does not journal them.
  The writer side is hosted (the model program), not the guest kernel.
- **Guest execution, ten profiles** (`ext4/durable-power-cut-matrix` debug test
  point, `tests/fixtures/ext4_durable_workload.hpp`): the writer runs a 77-step
  workload on a RAM disk inside the debug kernel, then recovers every flushed
  cut and every fourth all-issued cut on a copy-on-write view; each recovered
  tree must match a step boundary, and the final image (journal excluded) must
  hash to the value the hosted reference produced and e2fsck checked
  (`scripts/make_ext4_durable_fixture.py --check`, which
  `scripts/test_ext4_durable.py` runs first). A change of the allocation order
  needs a new header from the same script without `--check`. This runs the code on every
  CPU profile, including the big-endian ones; the disk is modelled.
- The OS lane (Virtio disk, journalled root, QEMU) is recorded in the OS repo.
  It also runs on 4 vCPUs on x86_64, aarch64 and rv64 (`test_durable_ext4.py
  --cpus 4`): kill/replay rounds, the age commit and the halt seal, with every
  kernel report showing 4 CPUs online, file syscalls running free of the BKL
  and every lock-check counter and lock violation count at 0.

## Known limits

- The age of a batch counts from the housekeeping pass before its first
  operation, so a commit can start up to one second early. Completion
  also depends on device latency and subsequent polling.
- Allocation is first fit; no reservation or locality goal.
- 31-byte VFS names and the 128-entry node cache are VFS limits, not ext4's.

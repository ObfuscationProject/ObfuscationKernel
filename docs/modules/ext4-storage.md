# Device-backed ext4

`Ext4FileSystem` is a kernel filesystem mechanism over the runtime `BlockDevice`
service boundary. `Ext4Node` integrates lookup, listing, permissions, creation,
read/write, truncate, symbolic links, unlink/rmdir, rename, hard links and synchronization with the generic VFS mount
namespace. The OS owns Virtio transport drivers, image creation and root selection.
The old `Ext4Volume` metadata reader and RAM-backed block models remain separate.

The ext4 and JBD2 mechanisms are declared in eight layered module headers under
`include/ok/fs/ext4/`; `Ext4FileSystem` and `Ext4Node` are in `layout.hpp`.
[`include/ok/fs/ext4/README.md`](../../include/ok/fs/ext4/README.md) lists the
modules, their layering and the private partials.

## Writer profiles

A volume with an internal journal selects the **durable** profile: JBD2
ordered-mode transactions, mount-time recovery and the orphan list,
`metadata_csum`, extent tree growth, htree directories, `flex_bg`,
`resize_inode` and uninitialised groups. Its admission rules, transaction
protocol, slice plan and evidence are in
[EXT4_DURABLE_WRITER](../qualification/EXT4_DURABLE_WRITER.md). A volume
without a journal keeps the **legacy** profile described below.

## Clean metadata cache

A writable durable mount with a working 4 KiB page allocator uses the
permanent root directory's otherwise unused `FilePageCache`. Page zero holds
tags. Each other page holds one clean 1, 2 or 4 KiB filesystem block. The
pages are allocated on demand from the same account as file data and
included in `cached_pages`. The limit including tags is the smallest of
64 pages, one page per 1024 managed frames and one eighth of `cache_pages`,
rounded down. Fewer than two pages disables caching. On 64 MiB this costs
at most 16 pages plus the file-page index (at most 16 entries, 640 bytes
on a 64-bit build, before slab rounding). There is no static payload.
An allocation miss can always use the caller's uncached buffer.

The cache covers inode table reads, directory lookup and enumeration
(including htree blocks), owner-checked extent mapping and the durable
allocator's inode and block bitmaps. Admission follows validation. A table
block tracks verified inode records separately. Directory and extent tags
include the inode and generation, and directory tags distinguish index
and root formats. Bitmap checks use the descriptor checksum fields, except
for a bitmap just synthesized from an uninitialized group. Regular data,
symlinks, superblocks, descriptors, journal traffic and the committed-home
reads used by ordered allocation do not enter this cache.

The running transaction wins on every read. A frozen transaction stays
authoritative until checkpoint completion. Neither supplies cache fills.
Staging, direct writes and forgetting a freed block invalidate all tags
for its physical number before reuse. Undo cannot restore a stale tag.
A failed check discards the suspect image. A failed mount operation that
quarantines the volume, whole-batch abort, clean seal and destruction
discard the cache. Journal replay, including revokes, precedes allocator
binding. A new volume starts empty. As with file pages, the mounted device
must have a single writer. Out-of-band changes require a new mount.

Free slots precede round-robin replacement. File-page allocation pressure
drops metadata before file eviction or write-back. Metadata reads and
periodic `commit_due` also release the entire cache when free frames fall
to the atomic reserve plus 1/32 of managed frames. Reclaim runs under the
provider gate, never from an allocator callback.

## Durable journal reservations

Under the provider gate each mutation reserves its worst case before its
first change. A reservation can synchronously checkpoint the earlier batch.
It fails without staging the operation if even an empty transaction is
too small. The 96 payload slots include forgotten images until commit.
The usable JBD2 ring must fit two copies of the payload budget with their
descriptors and commit records. If the 40 undo slots could run out first,
the writer checkpoints before starting the step.

The following conservative bounds count filesystem blocks. One allocation
costs a bitmap and descriptor, with the superblock shared across the step.
A stale allocation hint can also initialize one extra bitmap and descriptor
before wrapping. One extent insertion costs at most 14 blocks excluding the
inode, superblock and hint allowance. That covers four allocations (data
and three tree blocks) and both sides of three splits. A directory insert
reserves 53 including the parent inode, superblock, hint, four existing
htree blocks and up to three new directory blocks with their mappings.
Inline directory expansion fits the same bound. Nested helpers never start
a checkpoint inside a namespace change. In isolation, inline conversion
costs at most six images for regular data and seven for a directory,
whose contents are themselves journalled.

| Operation | Payload bound |
| --- | --- |
| Read or listing with atime, set times, chmod, change mode, chown, mount free-count correction | 1 each |
| Write-through write or append | 18 for the first block or a new mapping, 1 for a later overwrite |
| Write-back write or append | 60, 32 or 18 per page on 1, 2 or 4 KiB blocks |
| First write to an inline file | Add 2 for the conversion allocation |
| Create file, socket, directory or symlink | 59 including the child inode and optional block |
| Hard link | 54 |
| Rename including replacement or cross-parent directory move | 62 including two possible inline conversions and the victim |
| Unlink or rmdir | 8 before detached-inode cleanup |
| Truncate to the same size or grow | 1, or 6 with inline conversion |
| Shrink, last close, immediate reclamation after removal or replacement, classic orphan or orphan-file recovery | 56 per step |
| Clear the orphan-file feature marker after cleanup | 1 |

The old write-back reservation was 24 per page. Write-through asked for
16 only when allocating. Namespace and single-inode changes relied on
batch headroom or an inner conversion check. Free-count correction,
orphan cleanup on mount and resize had no operation-wide reservation.
Last close used the same 40 slots as the batch pressure threshold.

For a single shrink, let G count the groups containing freed data or tree
blocks and D the descriptor blocks covering them. A single transaction
could need G + D + 6 slots including the superblock, inode, up to three
surviving tree blocks and a partial tail. Deleting the whole inode could
need G + D + 8 including the inode bitmap and descriptor, attribute
release, chain predecessor or orphan-file slot. G can reach 1024 and D
can reach 64. The old 40-block batch headroom did not bound either case.

The right-to-left walk stops starting new groups or subtrees after adding
32 slots. Starting at 31 it can still charge three for the last group,
six for unwinding three tree levels and six for collapsing the root.
Ten more cover the inode, superblock, tail, predecessor, orphan-file slot,
attribute and inode allocation metadata with one slot spare. Reserving 56
leaves at most 40 earlier slots to undo, even if many freed blocks have
staged images to forget. Writable admission checks that one such step fits.
After the first commit the truncate has the transaction to itself, so later
steps stop at 72 slots unless the log is too short for 96. Neighbouring
blocks of a scattered file otherwise reach 32 slots after a few blocks each
time. All steps run under the provider gate, and other calls wait for them.

The first split publishes the target size, any zeroed tail, the shortened
tree and a classic orphan link in one transaction. A file unlinked while
open stays at its existing place on the chain. Each step saves the updated
tree, checksums, block counts and allocation state before checkpointing.
After replay, writable mount resumes a linked regular file at its recorded
size and frees an unlinked inode completely. Inode flags that refuse writes
(chattr +A) do not stop it. A linked file without a plain extent tree keeps
its blocks and only leaves the list. Only the final step retires
the marker. A cut during recovery can repeat this process. Truncates that
fit one step need no new orphan link.

An orphan-file block holds up to 254, 510 or 1022 entries. Recovery
checkpoints one victim and its cleared, checksummed slot together before
processing another. Clearing `orphan_present` takes one superblock image
after all slots are empty.

## Durable allocation and ordered data

Until the first block free in a batch, a clear allocation bit cannot have
a committed owner. Allocations only set bits. A group marked
`BLOCK_UNINIT` has no committed file blocks, and initialization reserves
metadata and padding and checks the free count before publishing its bitmap.
After a free, candidates in staged bitmaps still require the home descriptor
and, for initialized groups, the home bitmap. Undo restores staging and can
only overcount frees. Whole-batch abort discards staging with the count.

Ordered write-back tests freshness against home ownership. It borrows the
journal payload buffer for the last group's home descriptor flag and bitmap.
The provider gate excludes mutations and checkpoint writes have yet to start,
so the home image stays fixed. A group change replaces the snapshot. Return
or error ends its lifetime before the journal uses the buffer.

For a 4 KiB block, successful ordered submission covers the entire dirty
page. The page stays dirty and ineligible for eviction. The first flush
makes the data durable before a commit can expose it. After the commit
barrier, the overwrite pass retires this submission once without writing
again. Dirtying a page clears its submission flag. An ordered I/O error
quarantines the mount before commit. Overwrites still wait for commit and
1 and 2 KiB filesystems retain both passes because one page can mix owners.

When a shrink ends inside a mapped block, the writer journals the block
with its discarded tail zeroed alongside the shorter inode and checkpoints
both before returning. Recovery keeps the old contents or the shorter file
with a cleared tail. A later append at EOF can expose zeros before its
overwrite reaches home. Ordinary appends keep their existing batching.

Durable block allocation starts just past the last allocation, skips full
bitmap bytes and wraps through the skipped prefix before reporting no space.
The hint conveys no ownership. Frees and undo may leave it stale. Every
candidate still needs a clear bit, a valid data address and the same
committed-owner check. Exhausting the volume returns `no_space` for both
file data and the blocks needed to grow or split the extent tree.

An initialized inline extent can grow in place when the logical and
physical blocks are contiguous and the resulting length fits the 32,768
block limit. This path updates the extent length and inode sector count
without constructing the tree workspace. Mapping reads tree scratch only
after a successful block read on descent.

The separate bounded writer selected by `--journal_root=mounted-metadata`
accepts wall-clock seconds from 0 through 2147483647 (2038-01-19 03:14:07 UTC).
Outside that range it refuses timestamped data writes and mode or owner changes.

## Supported on-disk format (legacy profile)

The initial writer deliberately supports a bounded, non-journalled ext4 subset:

- 512-byte device sectors; 1, 2 or 4 KiB filesystem blocks; 128/256-byte inodes.
- At most 32 block groups, 32-bit filesystem block addresses and file sizes.
- `extent`, `filetype`, `sparse_super`, `large_file` features only.
- Extent tree reads up to depth three; writes/truncate require inline extents,
  at most four physical runs. Sparse holes read as zeros. Initialized extents
  beyond EOF and unwritten-extent mutation are explicitly unsupported.
- Regular files, symbolic links and ordinary linear directories; Linux-layout 32-bit uid/gid updates; other creator OS layouts are rejected.
- 128 cached nodes, 31-byte component names, 64-entry directory listing buffers.

In this profile journal replay, metadata checksums, indexed directories,
64-bit group descriptors, bigalloc and inline data are not implemented (the
durable profile adds the first three). Unsupported feature bits are rejected
before any write. The durable profile accepts `64bit` and `orphan_file` within its geometry
limits. The legacy profile rejects both. ObfuscationOS `tools/mkext4.py` produces the supported
format explicitly, with initialized inode tables and no journal.

## Symbolic links

The on-disk representation follows Linux 6.13.4
[`fs/ext4/namei.c`](https://github.com/gregkh/linux/blob/v6.13.4/fs/ext4/namei.c) and
[`fs/ext4/inode.c`](https://github.com/gregkh/linux/blob/v6.13.4/fs/ext4/inode.c),
cross-checked with e2fsprogs 1.47.0. Targets of 1–59 bytes
use the 60-byte inode `i_block` field with a trailing NUL, zero `i_blocks` and
no extent flag. Longer targets use one initialized extent-backed block, also
NUL-terminated. The stored size excludes NUL; block accounting uses 512-byte
sectors. The reader also accepts the canonical legacy one-direct-block symlink.
No general indirect-block file implementation is implied.

Creation sets mode `0120777` and full 32-bit owner IDs before inserting a type-7
directory entry. Reads return target bytes, including bounded offset reads;
regular writes and truncation cannot overwrite the target. Hard links and
rename preserve the symlink inode itself. Unlink and replacement free inline
links without interpreting pathname bytes as block pointers, and free a block
link only after its last name and retained reference are released.

Targets must be nonempty, contain no embedded NUL, and fit in one filesystem
block including their terminator. The public pathname resolver independently
limits expanded pathnames to 255 bytes and 40 link traversals. Encrypted,
EA-backed and inline-data symlinks, malformed block accounting, holes, unwritten
extents and pointers into filesystem metadata are rejected. This does not add
support for arbitrary modern ext4 feature combinations.

## Persistence and failure handling

Block and inode allocation update bitmaps and free counts. Unlink removes the
name immediately; an open inode remains available until its last description
closes, then its blocks and inode are returned to the allocator. Directory
creation/removal updates link counts and group directory counters. Hard links
share the same inode and retain it until the last name and open reference are
released. Rename handles files, directories, replacement, same-inode no-ops and
cross-parent `..` updates. VFS rejects cross-mount moves and mount-point changes;
directory moves reject cycles and non-empty replacement targets.

Every node operation passes one per-filesystem operation gate. It covers
synchronous I/O, checkpoint transitions and the drain of detached inodes.
A checkpoint may release it between steps as described below. The gate records its owning CPU:
reentry from that CPU (a provider callback) returns `busy`, while another CPU
waits for the gate, marked SPINNING, and then makes its identity checks. The
hold is recorded at lock rank `fs_provider`, below the description position
lock. A last release of an unlinked inode runs the drain inline only when the
gate is free and the checkpoint idle. Otherwise the operation or checkpoint
finisher drains it.
`Ext4Node::concurrent_io()` reports this self-serialization; journalled mounted
metadata, RAM, devfs, simplefs and FAT nodes do not claim it.

Namespace mutation is serialized by the VFS lock. If a multi-write rename/link
fails after changing metadata, the mount is quarantined and cannot be marked
clean by a later sync. This preserves failure detection, not rollback or power-loss
atomicity.

Symlink creation initializes its target and inode before directory publication.
Ordinary pre-publication allocation/capacity failures reclaim its own block and
inode; a successful rollback permits later sync. Any I/O failure, including
during rollback, instead quarantines the mount and stops further writes.

Before the first mutation, the filesystem clears the superblock clean bit and
flushes it. Synchronization flushes data/metadata, then marks the volume clean
and flushes again when no unlinked open inode remains. An interrupted mutation
or unclosed orphan leaves an unclean volume; the next writable mount refuses it
and requires offline `e2fsck`. This is not journalled or crash-atomic storage.
Device and detected metadata failures quarantine the mount, reject subsequent
writes/sync, and return EIO rather than a user-pointer fault. If committing the
clean marker fails, the filesystem attempts to persist the dirty marker again;
a permanently failed device cannot guarantee that recovery write. No probe or
mount formats a disk, and errors do not trigger automatic repair.

The quarantine answers every later write, create and fsync with a generic EIO,
so the first latch's cause is kept apart. Each site that sets `failed_` notes
its name and the Status message into `ext4_detail::latch_record`
(`src/fs/ext4/latch.hpp`, private, so the SDK headers and module ABI are
unchanged) on the transition only, and the first note since boot wins:
`io_status` (a device or metadata status, e.g. "Virtio block completion timed
out"), `drain_detached`, `restore_dirty_marker`, `node` (an inode number out of
range), `undo_abort` and `journal_commit` (durable writer), and
`namespace_mutation` (named in `finish_operation`, since `NamespaceMutation`'s
destructor is an inline in the exported `layout.hpp`). The fs code prints
nothing: the native runtime's interrupt report prints the cause once, on its
first pass after the latch, as
`OK_EXT4_LATCH scope=hardware site=<site> reason="<message>"` (quotes and
control characters in the message are replaced, 96 bytes at most). A
remount clears `failed_` but not the record.

## Split checkpoints on a durable mount

The runtime can leave a durable ext4 checkpoint on the mount and return to
the scheduler. This applies to file `fsync`, `fdatasync`, native persistent
sync and the periodic age check. Direct kernel calls without a `SyncScope`,
pressure commits inside mutations, recovery and the shutdown seal run to
completion. A flush on a synchronous transport can still halt a CPU for
the entire device latency. A 2 ms target between steps cannot bound that
latency.

### What can be pending

1. Under `fs_provider` the writer still prepares ordered data, the journal
   superblock, recovery marker, descriptor and payload blocks, and the
   commit record synchronously, with their original barriers.
2. The mount records the next log head and starts the commit-record flush.
   Only after that barrier completes can it issue home writes in transaction
   order. Each submission describes at most eight blocks from the fixed
   transaction array. Dirty overwrite pages still go home synchronously.
   The home flush must complete before advancing the journal sequence,
   dropping undo and transaction state or counting a commit. The periodic
   commit ends here.
3. Explicit sync also empties a nonempty log and flushes it, clears a set
   recovery marker and waits for the final device flush. Even an already
   empty, clean journal gets that last flush. Only completion permits a
   successful return. Submission and completion errors quarantine the mount
   and surface as EIO. No flush is combined with another or replaced by a
   write. The current block API has no separate FUA argument.
4. At a pending submission or between timed steps, the operation returns
   through the gate. Only the mount retains the outstanding batch. The
   calling thread keeps a counted description and a generation ticket.
   The per-CPU binding that offered the ticket ends before parking. Device
   waits use a scheduler retry deadline of 1 ms. Time slices requeue
   immediately. CPU 0 polls a periodic ticket on each housekeeping pass
   and still starts new age checks at most once per second. Hook removal
   drains its ticket before the provider can go away.

There is one transaction image. An arriving operation finishes the old
checkpoint under the gate before starting its own undo record. It can
therefore wait synchronously for a device, even on a different inode.
This lets a path walk or mutation that already did work continue safely.
A last release can leave a detached inode for the finisher. A late poll
of an already completed generation never advances a newer one. A failed
mount returns an error to late polls too. Exit drains an outstanding
submission before dropping the pin. No caller runs another thread from a
device wait or keeps a gate across a scheduler turn.

After COMMIT, CPU 0 waits for native steps to leave, stops the age hook
and polls its ticket through the filesystem before storage revalidation.
Only the filesystem can consume the completion and advance the journal.
An error stops shutdown. The driver's deadline for each request is the only
time limit, so a slow disk delays a shutdown and does not fail it.
PREPARE and refused COMMIT leave housekeeping running.

The other split ticket belongs to a file call. Group exit drains even a
parked fsync before the child can be reaped. Page-cache write-back uses
synchronous block writes. Native shared file mappings use shared memory
and cannot map an ext4 file.

### Driver and SDK boundary

`ok/block/submission.hpp` adds the optional `driver::BlockSubmission`
companion. `Ext4MountOptions::submission` defaults to null. Its `device()`
must identify the mounted device. The companion and device must outlive
the mount. `submit_writes` borrows the descriptors and bytes, and
`submit_flush` submits a barrier. Only one request may be outstanding.
A failed submission borrows nothing. `poll` returns false while pending
and releases all borrowing and DMA ownership on success or error. The
driver must preserve device ordering and barrier semantics, serialize
other device users, drop every CPU lock before returning and permit
another CPU to poll. A synchronous drain must make progress with no
scheduler turn, including a bounded device timeout.

The `BlockDevice` virtual interface is unchanged. Existing providers use
synchronous methods, with possible yields between checkpoint steps.
`Node::write_some` adds a virtual method for counted writes. Its default
calls `write` or `append` and reports the full successful span. Ext4
resolves append under the provider gate and returns the actual start and
accepted byte count. Write-back records the prefix after each cache page.
Both legacy and journalled write-through record it after each filesystem
block, including a partial first block. If a legacy inode update fails,
only overwritten bytes already mapped inside the old file size count.
Journalled write-through stages the inode before overwriting data in
place. If a later block fails and the batch is lost, the count still
includes the contiguous prefix overwritten through committed mappings
inside the committed file size. It stops at the first byte that needs a
discarded allocation or size change.
A failed batch commit takes precedence over the allocation error and
leaves the description position unchanged for that operation. An accepted
write can still require a later sync for durability.
The exported mount options and filesystem layout change. Apply the
worktree's single module ABI bump at merge and rebuild the paired
ObfuscationOS SDK consumers. The paired OS mount passes the virtio-blk
companion when available. The kernel RAM model does not exercise that
transport.

### Remaining work for fully sleeping commits

- In the OS virtio-blk module, retain ring descriptors, DMA buffers and a
  generation until the used entry is consumed. Publish completion from
  the bottom half and wake the matching ticket after releasing the ring
  lock. Recheck after arming to cover an early completion. Keep deadline
  polling for lost interrupts and drain or reset DMA before timeout
  retirement. Test CPU migration, hotplug and device removal.
- Move the preparation cursor and every outstanding journal or superblock
  image off the stack. Freeze ordered page contents before submission and
  pin them until completion. Advance a phase only after all its writes and
  required barriers succeed. Preserve any transport FUA requirements.
- Reserve separate bounded storage for a running transaction and its undo
  state. Keep the committing versions immutable. Charge both versions
  before admitting a mutation. Delay reuse of freed blocks until checkpoint
  completion. On a buffer conflict or insufficient credits, park before
  side effects on the owning generation and revalidate on wake. Cover
  namespace walks, faults, orphan cleanup and reclaim as well as file
  transfers. A path that already mutated state cannot simply retry.
- Drain both generations at shutdown and propagate failure to every
  dependent waiter. Repeat the full power-cut matrices and compare recovery
  with e2fsck. Measure peer latency separately with throttled guest disks.

## Validation

`python3 scripts/test_posix_ext4_truncate.py` includes the hosted counting
disk model. It checks absolute and dirfd-relative RAM churn, a five-directory
open and the file reads of a small static image (script probe, ELF prefix,
one load segment). It exercises allocator pressure, replacement, abort,
block reuse, concurrent gate owners, checksums and failed reads. It does
not enter user mode.

`python3 scripts/test_split_file_io.py` compares delayed and synchronous
write and flush traces and final images, injects failed barriers and
exercises an arriving writer with a two-page cache. It also checks report
visibility during a flush and drains a periodic checkpoint before sealing.
These are hosted models.

`python3 scripts/test_ext4_fs.py` builds a hosted file-backed block adapter,
mutates/reopens images at all three block sizes and checks each with `e2fsck -fn`.
It covers overwrite, zero write, holes, truncate, open-unlink lifetime,
mkdir/rmdir, rename, hard links, directory topology and repeated allocation/free.
Symlink coverage crosses the 59/60-byte representation boundary, checks the
255-byte and filesystem-block limits, uses `debugfs` upstream fixtures, validates
generated inode flags/accounting/bytes, and includes legacy direct-block unlink,
replacement and retained reference release. A separate hosted cache/durable-disk
model injects read, partial-write and flush failures across the three block
sizes, including symlink creation, link, unlink, rename, replacement and capacity
rollback. Logical extent-capacity
failures also verify quarantine after a partial namespace change. It also checks malformed metadata, pinned/unlinked node lifetime and
32-bit owner IDs. Its first case drives a device timeout through a write and
checks the latch record's site and message, that the EIO answers after it do
not repeat the message, that the report claims it once and that a later
latch keeps it; a second run (`namespace-latch`) checks the
`namespace_mutation` site in a fresh process. These are failure models, not physical power-loss tests.

`python3 scripts/test_ext4_gate_concurrency.py` is a model test of the operation
gate with host threads standing in for CPUs: concurrent read, write and fsync
from two CPUs, a waiter marked SPINNING, busy only on same-CPU reentry, a
release deferred to another CPU's operation, and the `fs_provider` rank. It also
runs the VFS/ext4 callback lock control and release integration tests. Each is
built with and without `OK_LOCK_DEBUG`; `--tsan` runs them under ThreadSanitizer.

The separate OS `scripts/test_persistent_ext4.py` boots a real Virtio disk,
loads `/init` and applications from ext4, writes a note, renames files/directories and creates hard links through native
syscalls, flushes, restarts QEMU on the same image, reads each surviving name,
and cross-checks contents, inode identities and link counts with `debugfs` and `e2fsck`. Its `scope=hardware` means QEMU guest
execution; physical machines and hardware SMP have not been validated.

Run `python3 scripts/test_vfs_namespace.py` for RAM namespace, reference lifetime,
mount isolation and capacity coverage; `python3 scripts/test_process_resources.py`
checks POSIX permissions and retained cwd/dirfd behavior on all ten host profiles.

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
[EXT4_DURABLE_WRITER](../qualification/EXT4_DURABLE_WRITER.md). The rest of
this page describes the **legacy** profile, which a volume without a journal
keeps unchanged.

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
before any write. The default modern `mke2fs -t ext4` feature set (`64bit`,
`orphan_file`) is not writable by either profile. ObfuscationOS `tools/mkext4.py` produces the supported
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

Every node operation passes one per-filesystem operation gate, held across its
device I/O and the drain of detached inodes. The gate records its owning CPU:
reentry from that CPU (a provider callback) returns `busy`, while another CPU
waits for the gate, marked SPINNING, and then makes its identity checks. The
hold is recorded at lock rank `fs_provider`, below the description position
lock. A last release of an unlinked inode runs the drain inline only when the
gate is free; otherwise the current owner drains it when it finishes.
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

## Mapped file I/O

Only the durable writer with a bound FilePageCache participates. The VM
cannot map a storage frame directly because native translations, retirement
and futex pins require a native user frame. The first mapping fills that
frame through a regular read under `mapped_file`. While it is indexed,
every successful node read substitutes the mapped bytes for the overlapping
range. Each completed cache-write chunk updates the same range of the
mapped frame before releasing the gate, including append and a prefix
completed before an error. Cache eviction and refill therefore cannot
expose an older disk copy. Unmapped offsets always use the storage cache.

For writable MAP_SHARED, ext4 checks the inode and the page-rounded
range up to EOF at mmap time. The durable writer accepts plain extent
inodes and supported inline data. It rejects extra extent inode flags
such as noatime (`chattr +A`) and writes into unwritten extents such as
preallocation from `fallocate`. A sparse hole can be allocated normally.
A read-only mapping of an unsupported range cannot gain write access
through mprotect. Admission reserves no space and cannot predict later
changes to the file or failures during inline conversion.

The VM writes dirty pages through Ext4Node::write, clipped to the current
size. This uses the ordinary allocation, undo, journal and ordered data
paths. The provider skips copying this write back over a concurrent mapped
store. The node remains retained through close, unlink and replacement.

munmap, MAP_FIXED replacement, exec and exit transfer dirty data to the
writer after retiring translations. These operations do not force a
device flush. Each commit_due poll also transfers mapped changes before
the batch age and pressure checks. Clean frames leave the index once
their aliases and pins are gone. A failed transfer stays queued for retry
while the file has a link, a mapping or an open description. With no
aliases, the VM checks for zero links before checking that it holds the
last reference. This counts an open that raced the last unlink. Once all
three are gone it discards the dirty data and saved error. A failed final
node release consumes the reference and remains a provider failure.

After a full scan finds no allocatable block, the durable allocator
remembers a count of zero. Each block restored by rollback adds one
to the count. Retries start in the groups of the last allocations,
in reverse order, and decrement the count on success. At zero the
allocator returns ENOSPC without reading another group descriptor.
This covers partial pages and extent tree growth. Inode allocation
and writes to existing blocks still proceed.

- All explicit block frees go through `free_number`. `extent_truncate`
  frees data and tree blocks on shrink and orphan reclamation.
  `release_inode` also handles long symlinks and calls `attribute_release`
  for external attribute blocks, freed on their last reference.
  `create_symlink_active` can return a block on rollback. A block
  allocated in this batch can be reused at once, so a free invalidates
  the count.
- `journal_commit` releases blocks freed in the batch that were still
  owned on disk. A commit without frees preserves the result.
- `journal_abort` and `mount_active` reset the count to unknown.

fsync, fdatasync and persistent sync transfer mapped changes for the
named node only. Hard links share one node. msync selects each file
in the range once and completes all selected syncs. Filesystem sync,
detach and freeze_clean visit the whole mount. All run the mount's
durability barrier even after a transfer error. Within one file's write
pass, other errors take precedence over both ENOSPC and unsupported
writes. A failed file barrier also takes precedence over either. Other
staged data can commit even when a sparse page needs space the volume
lacks. Device failures still quarantine the mount.

The first pending background, retirement or mount-wide transfer error
stays with the file until its next explicit file sync, even if a retry
has succeeded. A mount-wide sync reports current failures without
consuming the saved error. A fresh failed write on a later sync is a new
failure. Clean frames can be freed while the file retains a saved error.
When the file table is full, a new mapping takes the entry of a file with
only a saved error that nobody has open. Unwritten pages keep their
slots. If 64 closed, linked files have unwritable pages, a shared mapping
of another file fails with ENOMEM until a slot can be reclaimed, for
example after space is freed and write-back succeeds.

Detach and freeze_clean refuse live mappings, pins and unwritten pages
while the system runs: the caller can free space and try again.

After userland retires, shutdown first releases unlinked files with no
other references so their blocks can satisfy the final retry. It gives
up pages only when all remaining write failures for that file are
`no_space` or `unsupported`. Any other error keeps the failed pages
and holds shutdown, even on an otherwise healthy mount. Each file that
lost data gets one line.

    OK_STORAGE_LOST file="db" inode=12 bytes=4103 reason=ext4 allocation exhausted

`file` is one name of the file, without its directory (`debugfs -R 'ncheck
12'` finds the paths), and `bytes` counts the dropped pages up to the end of
the file. After the file barrier and before reporting or dropping any
pages, ext4 sets and flushes `needs_recovery` on the primary superblock.
Failure to persist it holds shutdown. The mount records the loss in
`Ext4DurableReport::data_lost`, so later barriers leave the flag set
even if detach or freeze fails. `freeze_clean` commits everything else,
sets the flag again and refuses later writes. The next mount or e2fsck goes through recovery.
The lost ranges read as they did before the stores. The kernel's last
line says `OK_SHUTDOWN clean=0`. A quarantined mount still refuses the seal.

Run `python3 -B scripts/test_mapped_files.py` and repeat with `--eager`.
These hosted checks use the VM mock and real ext4 code on 1, 2 and 4 KiB
block images. They bound descriptor reads during retries on nearly full
32-group volumes. The 4 KiB cases also exercise unsupported mappings,
open and unlink races, orphan release, loss before a refused freeze,
device failure and recovery by the kernel and e2fsck after shutdown.
These checks do not exercise guest faults or disk transports.

## A commit keeps the CPU

A journal commit writes its blocks and flushes the disk with the CPU halted
between two requests (`interrupt::wait_for_line`). Interrupts are served, but
no other thread runs on that CPU until the commit ends. On one CPU, one
program's `fsync` therefore stops every other program, the compositor and the
pointer included. The commit that housekeeping starts after `batch_seconds`
(5 s) and the one a full batch starts do the same.

Measured with ObfuscationOS `tests/musl/fsync_stall_static.c` (a child appends
4 KiB and calls `fsync`, ten times; the parent sleeps 1 ms at a time and
records its longest gap), x86_64 debug, QEMU without KVM, writes limited with
`throttling.iops-write`:

| CPUs | Disk | mean `fsync` | longest gap of the other program |
| --- | --- | --- | --- |
| 1 | not limited | 5 ms | 16 ms |
| 1 | 200 writes/s | 26 ms | 72 ms |
| 1 | 20 writes/s | 823 ms | 1555 ms, and it was stopped for 8.2 s of 8.8 s |
| 4 | 200 writes/s | 28 ms | 10 ms |

With more than one CPU only the committing CPU stops, together with every CPU
that enters the filesystem meanwhile: it spins at the `fs_provider` gate.

### Why the wait is not a sleep

- Every CPU runs one kernel loop on one stack (`module-services.md`). A system
  call runs on it, so a call that waited in the middle of a commit could not
  be switched away: its frames would lie under those of the next thread's call.
- The commit holds `fs_provider` (19) and `block_request` (20). A gate belongs
  to a CPU, not to a thread. Another call on the same CPU that reaches the
  filesystem gets `busy` for a re-entry, which is an error and no wait, and
  `lock_debug` would keep both holds on the CPU's record while unrelated calls
  run.
- Running other threads from inside the wait, as a non-task wait drives kernel
  tasks, has both problems and nests without a bound.

Releasing the gate around the flush is not an option by itself. Operations
would then change `transaction_blocks_`, the undo record and the dirty pages
of the transaction being written, which breaks the rule that a commit record
covers exactly the blocks logged before it.

### What it would take

1. **Fewer requests, no sleep.** The driver takes 4 KiB per request and the
   commit writes one block at a time. The descriptor and its log blocks are
   contiguous, and nothing orders them before the first flush, so one request
   with a scatter list can carry them; the same holds for runs of home blocks.
   This shortens the stop, keeps every flush where it is, and is independent
   of the rest.
2. **A commit task.** A kernel task has its own stack and may block. `fsync`,
   `sync` and the housekeeping commit hand the work to one task per writable
   mount and park the calling thread on a channel, as a stream read does. Its
   device wait blocks on a completion that the driver's bottom half gives;
   that needs a driver interface for "wait or block", since tasks run on CPU 0
   only and may not take the kernel lock.
3. **A gate a task can own.** `fs_provider` needs an owner that is a task, a
   hold that is not on the CPU's lock record while the task is blocked, and a
   distinct answer to "held by a sleeping owner".
4. **Admission before the call.** That answer may not surface in the middle of
   a call: `open` with `O_CREAT`, `rename` or `exec` enter the gate several
   times and cannot be started again. So every call that may reach the
   filesystem, and every file page fault, must ask first and park whole while
   the commit task owns the gate. Calls that never reach it (sockets, pipes,
   terminals, futexes, `poll`, input, shared memory) run on; those are what a
   desktop needs to stay responsive.
5. **What stays synchronous.** Journal pressure and a full batch commit inside
   an operation that has already changed state. These either keep the halt or
   need a second, running transaction beside the committing one, as jbd2 has;
   the undo record and the write-back order then need the same split.
6. **Shutdown.** `freeze_clean()`, reboot, CPU hotplug of CPU 0 and a failed
   device must wait for the task or end it, without losing the rule that a
   failure quarantines the mount.

The order of writes and flushes inside a commit does not change in any step,
so crash tests (`scripts/test_durable_ext4.py` in ObfuscationOS) keep their
meaning. Steps 2 to 4 belong together; step 1 can be done alone.

## Validation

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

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

## Node identities

Both profiles start with 128 ordinary slots including the root and 32
backed slots for system accounts (UIDs below 1000). The VFS passes the
lookup UID for the duration of the synchronous walk. Creation uses the
parent access context. System callers try ordinary capacity first. An
ordinary lookup of a reserved identity must replace its reserve slot
before sharing the same node.

The mount hashes inode numbers and node addresses separately. A miss
takes a vacant slot or evicts an idle identity. References, borrowed
pointers, dirty data and pins prevent reuse. A released borrowed identity
whose inode was freed remains a tombstone outside the inode hash.
When no ordinary slot is reusable, the mount asks the kernel object
allocator for one 4 KiB page. The mount uses its supplied page memory or
the registered storage allocator. Without either, only the backed slots
are available. Growth is charged separately from file data and limited to
one page plus one per 64 managed frames, up to 512 pages. The pages
stay at stable addresses until the filesystem object is destroyed.
Allocation failure leaves existing identities intact. Creation reserves
its slot before changing the namespace.

[Inotify](inotify.md) watches use the filesystem and inode number. A watch
does not retain an idle node. A namespace operation carries the affected
inode numbers and basenames to the gate handoff. After successful batch
processing it stages records before opening the gate. A failed operation
or failed batch stages nothing. The identity lock joins a racing last
release to the pending removal. A later last release retires the watch
before making the detached inode available for cleanup. Publication and
reader wakes happen after provider admission ends. A suspended write or
truncate reports its completed change when the sync ticket settles.

For a linear directory, the duplicate search retains the first usable
gap and its verified block until insertion. Removal retains the matching
block and preceding record offset. Only the current provider operation
can use these images. Inline expansion requires a new search and indexed
insertion still uses the htree writer.

The separate `Ext4MountedMetadata` provider orders successful namespace
publications and orphan retirement at the verified epoch transition.
It takes the queue lock before the mount lock. After dropping the mount
lock it stages the accepted change and unlocks before waking readers.

## Clean metadata cache

Maintained mounts decode timestamps while validating the inode. Metadata
queries and directory listings reuse those values for the same record.
After a clean seal, metadata still identifies those timestamps as
`maintained_ext4`. Unqualified read-only queries use `readonly_ext4`.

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
block tracks verified inode records separately. A verified hit copies just
the requested record. An unchecked record still takes the full block
verification path, even if a neighbour has passed its checksum. Directory and extent tags
include the inode and generation, and directory tags distinguish index
and root formats. The allocator checks a disk bitmap against its descriptor
once on admission. The mount seals its own staged images, including bitmaps
synthesized for uninitialized groups. Regular data, symlinks, superblocks,
descriptors, journal traffic and the home reads used to classify ordered
data do not enter this cache.

The running transaction wins on every read. A frozen transaction stays
authoritative until checkpoint completion. Neither supplies cache fills.
An inode read from a staged table copies just its record. The writer
remembers the last inode it sealed in that slot. Other records still need
their own checksum check. Undo and whole-block replacement clear that
identity. An access event reuses validation under the same provider gate
and still samples the clock independently.
Suspending a writer preserves unrelated clean metadata.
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
to the atomic reserve plus 1/32 of managed frames. These paths run under
the provider gate. Between operations the frame allocator can also evict
clean, unpinned data and metadata under the reclaim lock. An operation
excludes eviction while it borrows cache pages. Pressure during this
interval requests eviction at handoff. A suspended checkpoint retains
its batch and borrows dirty data frames, so clean pages are reclaimable
between gate holds. Submitted pages stay dirty until write-back completes.
The next operation publishes the updated cache count.

Recovery treats a torn trailing descriptor as the end of the log. A device
read error in any pass, including payload verification or the final read of
the recovered superblock, stops mount with the log and recovery marker
available for retry. A replayed superblock keeps the marker set until
the home writes and journal retirement are durable.

Replay may finish before orphan cleanup. If recovery stops in that
interval, the classic orphan head or the `orphan_present` flag still
blocks read-only admission, even with `needs_recovery` clear. A writable
retry finishes reclamation before publishing the root.

### Torn primary superblock

The primary superblock is written in place: with each change of
`needs_recovery`, outside the journal, and as a home block after a commit
that changed the free counts or the orphan head. The flag and those fields
are in its first 512-byte sector and `s_checksum` is in the second, so a
power cut between the sectors leaves a checksum mismatch. Without
`metadata_csum` there is no mismatch and either half is usable.

A writable mount of a journalled volume repairs exactly these two cases:

1. The checksum matches once `needs_recovery` is inverted. The write of the
   flag was torn. After the other admission checks, the mount writes the
   first sector back, flushes, and goes on as usual. One sector is
   assumed not to tear, so another cut leaves either version.
2. Otherwise the flag must be set and the log must hold a committed,
   unrevoked image of the superblock with a valid checksum. One sector on
   disk must equal that image. The other may differ only in the free
   counts, the orphan head, `orphan_present` and the checksum. The mount
   checks this over the whole log before it writes, and then the
   ordinary replay writes the image. A cut during the replay leaves a
   mix that the same rule admits again.

Nothing is written before the evidence is complete. Any other mismatch is
refused with "ext4 superblock checksum mismatch", as is case 2 on a
read-only mount. Case 1 on a read-only mount returns `denied`. Backup
superblocks are neither read nor written.

The format would allow `needs_recovery` to stay set from the first commit
to a clean unmount, as Linux does. That saves two superblock writes per
explicit sync. This writer still clears it: persistent sync promises an
image that is clean without recovery, and read-only mounts and image checks
rely on that. Home writes could tear either way.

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
| Create file, FIFO, socket, directory or symlink | 59 including the child inode and optional block |
| Hard link | 54 |
| Rename including replacement or cross-parent directory move | 62 including two possible inline conversions and the victim |
| Unlink or rmdir | 8 before detached-inode cleanup |
| Truncate to the same size or grow | 1, or 6 with inline conversion |
| Shrink, last close, immediate reclamation after removal or replacement, classic orphan or orphan-file recovery | 56 per step |
| Clear the orphan-file feature marker after cleanup | 1 |

Before binding the file cache the mount checks the empty journal against
one full page, including conversion on an inline-data volume. A shorter
ring keeps write-through I/O and exposes no page cache for disk mappings.
On 1 KiB blocks the minimum usable ring for write-back is 124 blocks
or 128 with inline data.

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
time. A caller that can yield also stops after 4096 frees, even within one extent,
plus up to three tree blocks on unwind or collapse. It yields after the
home barrier before starting another walk, even on a synchronous device.
It can also park at a commit barrier or home write. The mount keeps one checkpoint
generation across the steps, so no other operation can use the batch
between them. After each home flush the finisher reads the saved inode,
reserves the next step and walks the remaining tree from the right.
The last commit retires the generation. Direct truncation, recovery,
last close and synchronous helpers use only the journal limits. A stat
that drains a parked shrink can therefore finish a contiguous run in
one more commit instead of committing at every yield point.

The first split publishes the target size, any zeroed tail, the shortened
tree and a classic orphan link in one transaction. A file unlinked while
open stays at its existing place on the chain. Each step saves the updated
tree, checksums, block counts and allocation state before checkpointing.
After replay, writable mount resumes a linked regular file at its recorded
size and frees an unlinked inode completely. Both orphan formats preserve
regular-file policy flags such as nodump, synchronous writes and noatime
(`chattr +d`, `+S`, `+A`) during recovery. Ordinary extent writes still
reject those flags. Writable recovery refuses block maps, huge-file block
units, verity and other unsupported layouts with the chain entry or
orphan-file slot intact.
Linux or an offline recovery tool can then finish the shrink. Only the final step retires
the marker. A cut during recovery can repeat this process. Truncates that
fit one step need no new orphan link.

An orphan-file block holds up to 254, 510 or 1022 entries. Recovery
checkpoints one victim and its cleared, checksummed slot together before
processing another. Clearing `orphan_present` takes one superblock image
after all slots are empty.

## Resident file I/O

A write-back mount keeps the last checked non-inline regular inode for
unqualified I/O under the provider gate. Saving that inode, aborting the
journal or initializing the mount invalidates it. Quarantine and freeze
exclude this fast path. A resident read uses the checked size and one
search in the sorted page index. Matching first and last keys at the
expected distance prove that the intervening pages are present. The
provider copies each contiguous frame run once. VM overlays still apply.
An in-place write within one initialized extent can dirty the range in
one pass. Maintained mounts stage one timestamp update. A resident range
or a direct single-page overwrite on an unqualified mount can omit the
inode write when neither size nor mapping changes. Both still require a
device barrier. The per-page staging path saves the inode at each accepted
prefix because reclaim can commit it before the next page faults.

The maintained timestamp policy keeps strict access updates. The opt-in
`relatime` policy also accepts an access time newer than both mtime and
ctime until it is a day old. It skips an unchanged sample. Access-only
updates join the next journal transaction, explicit sync or clean seal.
A relative-time mount also checkpoints them after a day of monotonic age
from the first housekeeping observation. The default policy remains
unqualified.

Paged directory reads remember one continuation per volume. The next
matching inode and entry index resume at that byte offset in the checked
directory block. A namespace change invalidates the cursor.

## Sequential reads

Ordinary reads, executable scatter reads and the storage reads behind
shared faults use the same file pages on write-back mounts. Each node
tracks the last distinct page. Forward steps grow the window from one
page to two, four and eight including demand. A jump resets it to one.
Hits update the predictor without issuing I/O. Truncate and node reuse
reset it.

On a miss, read ahead only through whole pages of the same checked,
initialized extent before EOF. Stop at staged data, a resident page, the
mount charge limit or the allocator reserve plus a free-frame margin.
Speculation never forces a checkpoint. The provider protects the frames
from reclaim and drains the batch before returning. A queue that accepts
4 KiB transfers reads directly into separate frames. A legacy device
uses individual block reads. A failed speculative frame is discarded
without publishing it or failing a successful demand read. The device
can still quarantine its own session on an I/O error.

## Durable allocation and ordered data

The default batch holds up to 256 mutating operations. Age, credits,
dirty limits and explicit sync can end it earlier. Each home block has
one staging slot. Later changes replace that image.

For a first write of up to 4096 bytes to an empty extent file on a
4 KiB write-back mount, the writer can defer placement if its inode
table is already staged. It checks and reserves a contiguous run of up
to 64 blocks in an initialized group before acknowledging bytes. Free
space excludes promised blocks. Other allocations skip them. A block
free in the batch disables new reservations. Placement updates the
bitmap and counts together, installs one extent per inode and finishes
before ordered write-back. A conflicting namespace operation or access
to a pending inode forces placement earlier. Larger, fragmented or
ineligible writes keep the per-page allocation path. Each pending run
reserves three further journal images for bitmap, descriptor and
superblock.

Until the first block free in a batch, a clear allocation bit cannot have
a committed owner. Allocations only set bits. A group marked
`BLOCK_UNINIT` has no committed file blocks, and initialization reserves
metadata and padding and checks the free count before publishing its bitmap.
After a free, candidates in staged bitmaps still require the home descriptor
and, for initialized groups, the home bitmap. Undo restores staging and can
only overcount frees. Whole-batch abort discards staging with the count.

Ordered write-back tests freshness against committed ownership. The mount
keeps the last group's home descriptor flag and bitmap across waits, separate
from the data the driver borrows. The frozen transaction excludes mutations
and home metadata writes have yet to start. A group change replaces the
snapshot. Each checkpoint starts with no group selected. Single submissions
borrow frozen journal images or dirty frames until completion. A payload
starting with JBD2 magic needs a separate escaped copy. Tagged queues
pack adjacent blocks into mount-owned runs so independent frames can
share one submission.

The mount records allocations from both the ordinary allocator and
delayed placement. An undo may leave this flag set. Without allocations, ordered write-back has no new
blocks to classify and skips its page walk. The overwrite pass stops
after retiring the last dirty page. Neither shortcut removes a barrier.
Staged inode reads verify and copy the requested record. Updates patch
that record in place after saving undo, except at page acceptance where
the next step irrevocably accepts the page into the batch.

A mask on each dirty page records exactly which 1, 2 or 4 KiB blocks
completed in the ordered pass. The page stays dirty and ineligible for
eviction. The log flush makes those blocks durable before a commit can
expose them. The overwrite pass sends only remaining blocks after the
commit barrier. Dirtying the page clears the mask. An ordered I/O error
quarantines the mount before commit.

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

The separate bounded writer in `Ext4MountedMetadata`
accepts wall-clock seconds from 0 through 2147483647 (2038-01-19 03:14:07 UTC).
Outside that range it refuses timestamped data writes and mode or owner changes.
Its 255-byte component limit applies to lookups and namespace changes.
Longer components return ENAMETOOLONG before a directory search or update.
The bounded writer emits version 2 recovery witnesses when either name
exceeds 31 bytes. The name slots grow as needed. Patches can represent
zero-filled directory slack by length, and a move can reuse the source
name stored in the witness. Replay checks bounds and the full reconstructed
blocks' checksums. A transaction whose complete preimage still cannot fit
the descriptor is refused before writing. Short names keep version 1.
Drain a journal with a version 2 reader before returning to an older kernel.

## Supported on-disk format (legacy profile)

The initial writer deliberately supports a bounded, non-journalled ext4 subset:

- 512-byte device sectors; 1, 2 or 4 KiB filesystem blocks; 128/256-byte inodes.
- At most 32 block groups, 32-bit filesystem block addresses and file sizes.
- `extent`, `filetype`, `sparse_super`, `large_file` features only.
- Extent tree reads up to depth three; writes/truncate require inline extents,
  at most four physical runs. Sparse holes read as zeros. Initialized extents
  beyond EOF and unwritten-extent mutation are explicitly unsupported.
- Regular files, symbolic links and ordinary linear directories; Linux-layout 32-bit uid/gid updates; other creator OS layouts are rejected.
- 255-byte component names and 32-entry directory listing pages.

The legacy profile rejects journals, metadata checksums, indexed
directories, 64-bit descriptors, bigalloc, inline data and orphan files.
See the durable format limits above for the extra features it accepts.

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
limits expanded pathnames to 4095 bytes and 40 link traversals. Encrypted,
EA-backed and inline-data symlinks, malformed block accounting, holes, unwritten
extents and pointers into filesystem metadata are rejected. This does not add
support for arbitrary modern ext4 feature combinations.

## Persistence and failure handling

Block and inode allocation update bitmaps and free counts. Unlink removes the
name immediately; an open inode remains available until its last description
closes, then its blocks and inode are returned to the allocator. Directory
creation/removal updates link counts and group directory counters. Hard links
share the same inode and retain it until the last name and open reference are
released. Rename handles files, directories, symlinks and blockless socket
inodes, including replacement and same-inode no-ops. A directory move
updates `..` across parents. VFS rejects cross-mount moves and mount-point changes;
directory moves reject cycles and non-empty replacement targets.

Truncate invalidates the admitted node’s cache, including after unlink. A
retired borrowed node can still carry the same inode number after reuse.

Every node operation passes one per-filesystem operation gate. It covers
synchronous I/O, checkpoint transitions and the drain of detached inodes.
A checkpoint may release it between steps as described below. The gate records its owning CPU:
reentry from that CPU (a provider callback) returns `busy`, while another CPU
waits for the gate, marked SPINNING, and then makes its identity checks. The
hold is recorded at lock rank `fs_provider`, below the description position
lock. A last release of an unlinked inode runs the drain inline only when the
gate is free and the checkpoint idle. Otherwise the operation or checkpoint
finisher drains it.

The identity lock protects the total number of detached nodes and the subset
ready for destruction. A node becomes ready at detach if unreferenced,
otherwise on last release. Retirement removes it from both counts once.
The drain takes ready nodes directly from their list. The holder rechecks it under
the lock before opening the gate. Legacy sync keeps the volume dirty while
any detached node remains, even when none is ready.
`durable_report()` reads the last published snapshot under the identity
lock. It never takes the provider gate or inherits orphan cleanup.

Maintained timestamps follow the [strict provider policy](../qualification/MAINTAINED_EXT4_TIMESTAMPS.md).
Each nonzero regular read, including EOF, needs its own access event. A
successful executable scatter read is one provider operation with one inode
fetch and one access event across its spans. Separate reads on the same
open description still sample the clock independently.
`Ext4Node::concurrent_io()` reports this self-serialization; journalled mounted
metadata, RAM, devfs, simplefs and FAT nodes do not claim it.

The filesystem operation gate serializes namespace mutation. A VFS rename
compares the retained source and destination with the directory entries
under this gate, including an absent destination, and checks parent access
and sticky ownership again. The mounted metadata provider does this under
update admission. A changed entry returns a conflict before any write.
The VFS repeats the walk and checks. Both providers take the shared name
gate before admitting any name change, including direct calls. The fifth
attempt holds it exclusively from lookup through commit. Admission and
cleanup failures remain errors.

The block writer finds and retains or exposes an ordinary cache hit
under one identity lock. The provider gate protects a new reservation
until publication. Removal uses the inode number from the initial search.
Durable erase reuses the record location under the same operation gate.
An inline directory is searched again after expansion. Rename can reuse the
destination location for replacement and the source location if the edit
cannot move it. Insertion into the source directory and inline conversion
there require reloading the parent and finding the source again. Directory
emptiness uses the validated record walk. Journal reservations, block
validation and the order of namespace and orphan updates still apply.

For VFS removal both providers compare the current entry with the retained
victim before preparing a write. A replacement makes the VFS restart the
walk, including type and mount protection checks.
At commit the writer checks write and search access on the parent for
creation (including FIFOs, symlinks and sockets), hard links and removal. Removal
uses the current directory and victim owners for sticky directories. The
mounted metadata provider makes the same checks for the creation and
unlink operations it supports, before preparing the transaction.
If a multi-write rename or link fails after changing metadata, the mount is
quarantined and a later sync cannot mark it clean. Quarantine detects failure
without providing rollback or power-loss atomicity. The legacy writer therefore
looks for the blocks and the extent a new entry needs before its first write:
a full volume or directory answers `no_space` with nothing changed. This holds
for creation, links and renames under every timestamp policy.

A name is reported missing (`not_found`) only after every block that could hold
it was read and found sound. An I/O error, a damaged directory or index, an
entry whose inode is not in use, or a lack of memory keeps its own error, also
when only the cleanup after an unsuccessful search fails. Nothing remembers a
missing name: the VFS asks the filesystem on every walk. Names with equal
hashes can fill several leaves of an indexed directory whose index entries
then share one key. After a miss in such a chain the remaining leaves are read
one by one.

Symlink creation initializes its target and inode before directory publication.
Ordinary pre-publication allocation/capacity failures reclaim its own block and
inode; a successful rollback permits later sync. Any I/O failure, including
during rollback, instead quarantines the mount and stops further writes.

Before its first mutation, the legacy writer clears the superblock clean bit and
flushes it. Synchronization flushes data/metadata, then marks the volume clean
and flushes again when no unlinked open inode remains. An interrupted mutation
or unclosed orphan leaves an unclean volume; the next writable mount refuses it
and requires offline `e2fsck`. This is not journalled or crash-atomic storage.
Device and detected metadata failures quarantine the mount, reject subsequent
writes/sync, and return EIO rather than a user-pointer fault. If committing the
clean marker fails, the filesystem attempts to persist the dirty marker again;
a permanently failed device cannot guarantee that recovery write. The legacy mount does not format or repair the volume.
The durable path has separate replay and superblock recovery rules.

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
ordinary reads and each span of an executable image read use the mapped
bytes for the overlapping range. Each completed cache-write chunk updates
the same range of the mapped frame before releasing the gate, including
append and a prefix completed before an error. Cache eviction and refill therefore cannot
expose an older disk copy. Unmapped offsets always use the storage cache.

On the durable writer, `fallocate` flushes earlier writes, evicts the
file cache and stages a single transaction. Allocation and ZERO_RANGE
can keep the size. A reservation beyond EOF is unwritten until a descriptor
write initializes the entire affected block. Punching frees complete blocks
and edits the two partial edges in the journal. Existing data changes,
extent blocks, bitmaps, counters and the inode commit together. Newly
allocated initialized blocks follow the ordered data path. A refusal
before commit discards the staged range. The writer refuses live mapped
pages and changes larger than the transaction or journal can hold.

For writable MAP_SHARED, ext4 checks the inode and the page-rounded
range up to EOF at mmap time. The durable writer accepts plain extent
inodes and supported inline data. It rejects extra extent inode flags
such as noatime (`chattr +A`) and writes into unwritten extents such as
preallocation from `fallocate`. A sparse hole can be allocated normally.
A read-only mapping of an unsupported range cannot gain write access
through mprotect. Admission reserves no space and cannot predict later
changes to the file or failures during inline conversion.

Descriptor writes resolve append, copy each accepted cache-page chunk and
update its mapped aliases under the same `mapped_file` hold. The writer
can then park with the dirty storage frame frozen. Resuming the ticket advances
only the checkpoint. It never recopies input or updates an alias. A store
made while the writer sleeps therefore survives its completion.

Captured file sync, truncate and periodic write-back join an older
checkpoint before changing permissions or taking the dirty list. A
joining file call retries admission after the checkpoint. The mapping
gate excludes another split writer between admission and page transfer.
An admitted truncate revokes whole pages, discards their dirty entries
and zeros the mapped tail under the same hold before it can sleep.
A helper or exiting owner finishes the storage work without touching
the aliases again. A refusal before admission leaves the old size intact.
Calls without a ticket, including msync, detach and shutdown, drain
outstanding work synchronously before the provider copies page data.

The VM gathers up to eight adjacent dirty pages in file offset order
and clips the last run to EOF. Each run makes one `Ext4Node::write` call
through the ordinary allocation, undo, journal and ordered data paths.
The provider reports completed chunks without copying them back over
newer mapped stores. On a short write, the VM keeps the failed page
dirty and attempts the rest of the run. The node remains retained through
close, unlink and replacement.

Exit queues work as translations retire. An unlocked munmap, MAP_FIXED
replacement or exec can help after dropping mm. Each background call
takes at most 32 dirty pages across files, rotates the starting file
and leaves unfinished work pending. A pass ends at its original queue
tail so failed pages wait for another retry. Explicit barriers and
shutdown bypass the budget. When `commit_due` joins an older checkpoint,
housekeeping retries it as soon as that ticket finishes. Once admitted
it runs a bounded transfer before checking batch age and pressure.
Clean frames leave the index once their aliases and pins are gone.
A failed transfer stays queued for retry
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

Namespace changes check pending frees before their first mutation. Space
for up to three directory mappings includes tree growth, with additional
blocks for a child or inline conversions. If committed ownership could
prevent those allocations, the preceding batch checkpoints first. A
partial cached write counts only the blocks it touches and their possible
tree growth, so a small append need not force a full-page allocation.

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
lacks. A successful transfer can hand the barrier to the caller's ticket.
After a transfer error the barrier runs to completion in the same call
so that a later ticket result cannot hide the error. Device failures
still quarantine the mount.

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
while the system runs. The caller can free space and try again.
Before closing root admission, the clean seal drains ready orphans. A
remaining reference returns busy with the inode number, reference count
and one cached name of the unlinked file. Quotes and control characters
are replaced to keep the diagnostic on one line. The mount owns the text
until its next such refusal or destruction. Last close can still reclaim
the inode. The kernel permits a later seal attempt. The OS storage
service currently treats a failed shutdown seal as final.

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
block images. Delayed requests exercise mapped stores during a parked
write, joined sync and shrink, transfer errors, detach, shutdown and
read-back after remount. A 10 MiB write on small groups forces a second
shrink step. The model checks that a revoked dirty page stays detached
through the first commit and reads as zero after draining and regrowth.
The tests bound descriptor reads during retries
on nearly full 32-group volumes. The 4 KiB cases also exercise unsupported mappings,
open and unlink races, orphan release, loss before a refused freeze,
device failure and recovery by the kernel and e2fsck after shutdown.
These checks do not exercise guest faults or disk transports.

## Split checkpoints on a durable mount

A captured write that closes a batch waits for the checkpoint before it
reports the accepted bytes. The same mount cursor serves truncate, file `fsync`,
`fdatasync`, native persistent sync and the periodic age check. Direct
kernel calls without a `SyncScope`, pressure commits inside mutations,
recovery and the shutdown seal run to completion.

### What can be pending

1. In ordered mode the mount visits dirty nodes, pages and filesystem
   blocks in order. It saves the inode image and all three positions. It
   classifies allocations against the committed home blocks synchronously.
   A single submission borrows a dirty frame under checkpoint exclusion.
   A tagged queue uses an immutable mount-owned copy for each run. The page
   stays dirty throughout this pass. For a tagged queue, both data passes
   merge adjacent physical blocks within one file and phase, up to the
   transfer limit. One batch holds at most eight requests and 32 KiB of
   copied data. It credits completed pages only after every tag succeeds.
2. The mount keeps the current descriptor, log position and payload
   count across queue waits. A single payload can use the frozen transaction
   block directly. Escaped and queued payloads use mount-owned copies.
   It updates the journal superblock, sets and flushes the recovery marker
   when required, writes payloads and descriptors, flushes, then writes the
   commit record. Adjacent payloads share transfers up to the device
   limit. All retire before their descriptor. The isolated commit write uses FUA
   when available. Both the preceding flush and the commit flush remain.
3. The commit-record flush must complete before home metadata writes begin.
   Each batch describes up to eight blocks in transaction order, merging
   adjacent home blocks on tagged devices. The second data pass skips
   every completed ordered block, including on mixed pages.
   It marks a page clean only after its last required block succeeds. The
   home flush must complete before the journal sequence advances, the mount
   drops undo and transaction state or the commit count increases.
   Automatic and periodic commits end here.
4. Explicit sync empties a nonempty log and flushes it. It clears the
   recovery marker only when no detached inode remains and the mount
   has reported no data loss. Even an already empty, clean journal
   gets the final device flush. A submission or completion
   error quarantines the mount and surfaces as EIO. The transport must
   preserve every barrier.

On a tagged device the checkpoint submits each journal superblock and
recovery marker read and write separately. These transfers use the
ordered pass's bitmap buffer before descriptor construction or after
home write-back. Only a completed read permits patching the image. The
home marker write must complete before patching the staged copy, and
only the corresponding flush publishes the durable state. A captured
caller can release the provider gate and park at each transfer. Peers
can poll or finish the same checkpoint without borrowing a caller's stack.

When a rename replaces an open file, syncing the directory makes the new
entry durable. The old file stays usable through its references. The
journal can be empty with `needs_recovery` still set because the orphan
chain holds that inode. A read-only mount refuses the image. A writable
mount reclaims the orphan. On the live mount, the next sync after last
close can clear the marker once reclamation commits.

On a durable mount, quarantine also rejects inode reads under all
timestamp policies. A failed demand fill drops the file's clean pages so
the incomplete frame cannot be returned as data.

One transaction image stays frozen across turns. Before touching that
image, an arriving captured call joins the active generation. It can help
advance the checkpoint, then retries its own operation. An explicit sync
of a live node without mapped state or pending detached cleanup can join
an explicit checkpoint through its final flush. The provider admits no
later mutation between those calls. Peers share that generation's
success or error. Automatic commits and outstanding mapped work still
require the caller's own explicit sync. After eight checkpoints of
others without progress, a captured call drains the next one and keeps
the provider gate through cleanup, identity checks and undo setup. A path walk
or mutation that cannot restart safely drains synchronously. Last release can leave a
detached inode for the checkpoint finisher. Reclaiming it after the
checkpoint counts as a new mutation and starts the next batch's age
clock even when no dirty file pages remain.

Each pending batch has a generation within the mount checkpoint.
The mount fills free slots up to the advertised depth and polls every
accepted tag. A refusal or completion error stops further issue and
drains accepted siblings before the mount releases the borrowed storage.
The native step polls registered requests before scheduling. The mount gate
serializes pollers and protects the retired result until a finisher consumes
it. The runtime completes exact scheduler tickets after releasing the
provider and device gates. It rechecks after registration and keeps a 1 ms
retry deadline for lost interrupts. Late polls cannot advance another
checkpoint. The mount advances its checkpoint serial only on success.
A write or truncate ticket records ownership independently of its byte
count. Successful retirement survives a later device or last-close error,
including during cancellation. A shared explicit barrier also retains
its successful generation. Admission retries and subsequent operations
still see the failure.

CPU 0 advances one periodic ticket per registered hook after each deferred
task pass, outside timer callbacks. Up to eight mounts have independent
tickets. A pending device leaves the others runnable. The earliest
deadline wins. The primary registration replaces the set, while
`add_storage_housekeeping` appends another mount.

Housekeeping starts write-back at one quarter of the page budget dirty
or when free frames approach the object reserve plus 1/32 of managed
frames. A writer above half the dirty budget helps checkpoint. A miss at
the limit first reclaims clean pages and then drains dirty data when
necessary. Pinned pages and genuine allocation failures can still stop a
write.

A yielded checkpoint keeps the CPU runnable. A submitted
request sets a 1 ms fallback deadline and an IRQ can prompt an earlier poll.
The same deadline bounds direct user returns and idle. CPU 0 samples
a housekeeping sequence before polling. A remote handler that completes
after that poll vetoes the final halt or wakes it by IPI, even after the
router summary clears. The retry still covers missing hardware interrupts.
A driver that waits inside its own submission poll must follow the
[device completion contract](modules.md#device-completion-and-irq-polling).
CPU 0 starts new
age checks at most once per second. If the tick joined another checkpoint
before it could transfer mapped stores, it retries the hook on the pass
that finishes the join. After eight joins it drains the next checkpoint
under the gate. Admission resets the count for the next tick.
Without a tagged queue, superblock transfers remain synchronous even
with a write-only submission companion. The cursor can yield between
steps. The 2 ms slice target cannot bound a synchronous device call.

After COMMIT, CPU 0 waits for native steps to leave, stops all age hooks
and drains their tickets through the filesystem before storage revalidation.
Only the filesystem can consume the completion and advance the journal.
An error stops shutdown. The driver's deadline for each request is the only
time limit, so a slow disk delays a shutdown and does not fail it.
PREPARE and refused COMMIT leave housekeeping running.

Group exit drains a captured write, truncate or sync before releasing its
original references and claims. Cancellation drops an unpublished open
slot even when the truncate itself committed. A successful pending sequential write publishes
its resolved end offset even if the caller exits. If the final batch fails, the count and position
still include the chunk’s prefix checkpointed under cache, space or
journal pressure. This also applies when the next page fill fails.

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

A [tagged queue](drivers.md#tagged-block-io) returned by
`BlockDevice::block_queue()` takes precedence if its depth is positive
and it accepts a filesystem block. There is no new mount option.
With neither interface, the checkpoint uses synchronous methods and
can yield between steps.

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
When a batch fails, the description position includes earlier completed
chunks and any checkpointed prefix within the current chunk. An accepted
write can still require a later sync for durability.
Another mounted volume can own the slots of a [shared queue](drivers.md#shared-slots).
The mount then waits and does not quarantine itself.
See the [pending SDK layout changes](../qualification/ASTRA_4_BLOCKIO.md).
The hosted model does not exercise the ObfuscationOS virtio-blk transport.

### Remaining work for fully sleeping commits

- Allocation classification and metadata traversal still use synchronous
  reads. A queued page fill waits for its tags under the provider gate.
- Namespace walks, faults, mapped page transfers, orphan cleanup, reclaim and pressure commits
  still need safe suspension points. A path that has already mutated
  state cannot simply retry.
- Exercise IRQ delivery, polling, migration, hotplug and device removal on
  the paired driver. The [write latency gate](../qualification/WRITE_LATENCY.md)
  measures frame and wake gaps with a throttled virtio disk.

## Validation

`python3 scripts/test_posix_ext4_truncate.py` includes the hosted counting
disk model. Absolute and dirfd-relative RAM churn each require one
description allocation probe and no detached slot visits. A warm ext4
open at depth six takes 25 cache hits and copies 29,440 bytes (19 inode
records and six 4 KiB directory blocks). The model also checks the reads
of a small static image (script probe, ELF prefix, one load segment),
allocator pressure, replacement, abort, block reuse, concurrent gate
owners, checksums and failed reads. For a small linear directory it
counts one parent block per create or removal. For a single dirty
overwrite it checks one block mapping and no journal payload copy.
It does not enter user mode.

`python3 scripts/test_split_file_io.py` compares delayed and synchronous
write and flush traces and final images, injects failed barriers and
exercises an arriving writer with a two-page cache. It also checks report
visibility during a flush, automatic commits, wait races, concurrent pollers,
competing calls, cancellation and draining a periodic checkpoint before sealing.
The cached scalar cases check the actual frame addresses at the user-copy
and driver boundaries, a second-page fault followed by a delayed commit,
descriptor close during the wait and visibility through a mapped alias.
The truncate cases cover stop during admission, completion by path or
descriptor and group exit during an unpublished `O_TRUNC` open.
After a shrink inside a block, a captured append spans the retained block
and a fresh block. A cut with the overwrite pending must recover the cleared
tail and the new bytes in the fresh block.

`python3 scripts/test_ext4_durable.py` compares synchronous and
submitted traces and images, injects faults at each request in a small
growth transaction and includes a submitted batch in the recovery matrix.
The queued model checks that the waiter sees both halves of all four
superblock updates. It compares the result with a write-only companion
that rejects polls without a pending request.
The large and fragmented shrink matrices use delayed submissions under
journal pressure. They also check recovery after another cut during
cleanup and last release while a detached file's shrink is pending.
The matrix also tears primary superblock writes between their sectors. A
separate lane does so for every such write in both orders, cuts samples of
the repair at each of its own operations, and checks that other damage is
refused without a write.
These are hosted models.

`python3 scripts/test_shared_queue.py` mounts two volumes over one queue of
depth 1, 2 and 32 and over a bus without tagged I/O. Pairs of ext4, FAT32 and
exFAT write and sync on one and on two hosted CPUs, while one of them meets a
medium error or is removed. The other one must finish and keep its data.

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
rollback. A link and a rename into a directory without a free extent must be
refused before the first write and leave the mount writable. It also checks
malformed metadata, pinned/unlinked node lifetime and 32-bit owner IDs. Its
first case drives a device timeout through a write and checks the latch
record's site and message, that the EIO answers after it do not repeat the
message, that the report claims it once and that a later latch keeps it; a
second run (`namespace-latch`) checks the `namespace_mutation` site in a fresh
process. These are failure models, not physical power-loss tests.

`python3 scripts/test_ext4_reliability.py` compares random namespace and file
calls through the VFS with a flat reference model, on volumes with and without
a journal, checksums, a directory index and inline data. More names than node
slots and few page frames force eviction; some calls run without a free frame.
Volumes run with and without timestamp maintenance. An injected write error
leaves a part of the sectors written.
Other sequences keep the volume without free blocks or inodes, inject one I/O
error, and run on three hosted CPUs. An existing name may answer with an error
only while that error is explained, and never with `not_found`. After an I/O
error a journalled volume must mount with the names of one state since the last
sync. Every volume is then checked with `e2fsck -fn`. Fixed cases fail every
read of a cold walk, damage directory and index fields without a checksum to
catch it, exhaust memory, and spread names of equal hash over several leaves.
The sequences are fixed; `--seed` selects others. This is a hosted model.

`python3 scripts/test_ext4_gate_concurrency.py` is a model test of the operation
gate with host threads standing in for CPUs. It checks an overlapping writer
by reading back both writers' bytes, concurrent read, write and fsync
from two CPUs, a waiter marked SPINNING, busy only on same-CPU reentry, a
release deferred to another CPU's operation, and the `fs_provider` rank. It also
runs the VFS/ext4 callback lock control and release integration tests. Each is
built with and without `OK_LOCK_DEBUG`; `--tsan` runs them under ThreadSanitizer.
`test_ext4_mounted_rename.py --clean-image IMAGE` checks name changes through the
mounted metadata provider, with `e2fsck` on the result; the image comes from
`make_clean_ext4_fixture.py`.

For guest coverage, boot a paired OS with a writable disk, change names
and links, sync, reboot on the same image and check the surviving data
and inode identities. Keep guest results separate from hosted tests.

Run `python3 scripts/test_vfs_namespace.py` for RAM namespace, reference lifetime,
mount isolation and capacity coverage; `python3 scripts/test_process_resources.py`
checks POSIX permissions and retained cwd/dirfd behavior on all ten host profiles.

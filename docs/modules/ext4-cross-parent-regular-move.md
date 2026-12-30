# Bounded cross-parent regular-file move

`Ext4RegularMovePlanner::plan` in `include/ok/fs/ext4/dir.hpp` computes
the changes for the bounded mounted metadata provider. See
[ext4 storage](ext4-storage.md) for the separate device-backed writer.

The first profile moves a singly linked ordinary regular file into an absent
name in a different parent. Both parents use one checksummed 1 KiB directory
block. Names contain 1–255 bytes. The planner rejects `.`, `..`, NUL and slash. The
file uses at most 16 already allocated data blocks in initialized inline extents;
an empty regular file is also supported. The selected filesystem uses the
existing bounded 32 MiB, four-group metadata profile and an independently
checked empty orphan chain. Existing destinations, hard links, allocation,
directory moves, cross-filesystem moves and external extent or xattr trees are
outside this first profile. Existing destination replacement needs a separately
qualified orphan transition and must never silently select this absent-target
planner.

## Pure planner

`Ext4RegularMovePlanner::plan` consumes an explicit update, two complete parent
directory images, the three selected inode-table views, superblock, descriptors
and the selected allocation bitmaps. It checks geometry, UUID, descriptors,
allocation, inode generations and checksums, exact directory extent ownership,
both complete dirent streams, duplicate names, dot identities and parent link
counts before constructing output. File data may alias neither parent directory,
reserved metadata nor the journal. The source has exactly one directory alias
across the two checked blocks and exactly one inode link.

The result contains up to five full before/after home-block pairs: both directory
blocks followed by the two parent inode tables and the file inode table, with
duplicate table targets coalesced only when their complete old bytes agree. A
shared table accumulates all three inode edits without dropping an earlier edit.
The source directory entry becomes an unused record; destination insertion uses
the first fitting unused record, or the first fitting live-record slack. No
block or inode is allocated or freed. Both parents receive mtime, ctime and an
incremented version; the file receives ctime and an incremented version. Inode
checksums and both directory checksums are recomputed. Atime, file mtime, inode
number, generation, mode, ownership, size, extents and all link counts survive.
Unrelated inode slots and records survive exactly. Names in the result use owned
bounded arrays instead of retaining borrowed caller string views.

The planner has no device or write/flush callback. Normal refusals clear the
output. An output overlapping any input, including borrowed name storage, is
rejected before reset so that invalid aliasing cannot mutate an input view.
Structural and allocation inspection follows the existing namespace planner;
it is bounded admission rather than an assertion that a whole filesystem has
passed fsck.

## From plan to mounted rename

1. [Encode the preimage](ext4-regular-move-witness.md) with
   `Ext4RegularMoveWitnessCodec` in `dir.hpp`.
2. [Build and publish the journal](ext4-regular-move-transaction.md)
   with `Ext4RegularMoveJournalPlanner` in `dir.hpp` and
   `Ext4RegularMoveTransaction` in `txn.hpp`.
3. [Validate replay and complete recovery](ext4-regular-move-recovery.md)
   with `Ext4RegularMoveRecoveryBinding` and `Ext4RegularMoveCompletion`
   in `recovery.hpp`.
4. In `mount.hpp`, follow the [transaction owner](ext4-owned-regular-move.md)
   and the [mounted operation](ext4-regular-move-mounted.md). See the
   [integration model](ext4-regular-move-integration.md) for image tests.

## Hosted planner coverage

`tests/host/ext4_regular_move_plan_tests.cpp` covers three table-sharing layouts, exact preimages,
merged time/version updates, checksum validity, source data and identity
retention, unchanged unrelated inode bytes, unused-record and slack insertion,
owned name storage, and unchanged source/ancillary images. Refusals cover
checksum faults, stale generations, invalid names, same-parent misuse, existing
destinations, malformed and duplicate dirents, unallocated inode/directory,
source hard links, file-to-directory data alias, capacity exhaustion, all three
version-overflow positions and input/output aliasing.

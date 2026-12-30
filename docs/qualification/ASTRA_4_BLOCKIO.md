# Block I/O and cached file reads

## SDK coordination

This slice leaves the module ABI number unchanged. Include these changes
in the single revision at merge. Rebuild the architecture and mode specific
SDKs and the paired ObfuscationOS consumers together. Older native objects
cannot use the new virtual tables.

| Export | Change |
| --- | --- |
| `driver::BlockDevice` | Appends virtual `block_queue()`, default null. Rebuild derived devices. |
| `driver::BlockTransfer`, `driver::BlockLimits`, `driver::BlockQueue`, `block::Batch` | New request, limits, virtual driver interface and bounded batch. |
| `block::BlockSessions` and nested `Session` | Each entry adds the queue, limits, tag counter, outstanding count and eight slots. The session adds a private queue base and limits. |
| `fs::Node` | Appends virtual `read_positioned` and `reuse_lookup_metadata`. Rebuild all derived providers. FAT also overrides the existing `read_chunk` slot. |
| `fs::Ext4Node` and `fs::Ext4FileSystem` | Per-node read history, queue and limits, staged inode identities and a checkpoint with batch, completion indices, counters and 32 KiB data storage. |
| `fs::FatFileSystem` | One cached file range, node identity and offset. |

Rebuild enclosing objects that embed these types. `FilePageCache::discard_fill`
adds a nonvirtual method. The shared memory store changes inline code.
`BlockGeometry`, `BlockSubmission`, `SessionReport`, `Ext4MountOptions`
and the user ABI keep their layouts. The [virtio-blk adapter contract](../modules/drivers.md#tagged-block-io)
describes tag ownership, progress, barriers and shutdown.

### Cached transfers and group commit

The follow-up on this branch keeps the ABI number unchanged too.

| Export | Further change |
| --- | --- |
| `fs::Node` | Appends `positioned_range() const` with a false default. RAM, FAT and ext4 override it. Rebuild all providers and consumers. |
| `fs::RamNode` | Overrides the existing `write_some` slot. Its timestamp generation is now an atomic 32-bit value. |
| `fs::Ext4FileSystem` | Adds the last checked I/O inode, listing cursor, lazy access clock and up to 64 delayed inode numbers. The checkpoint gains log progress, descriptor state, home run counts and per-page submission masks. |
| `fs::Ext4TimestampPolicy` and `fs::Ext4MountOptions` | Adds `relatime` after `maintained` and changes the default operation limit from 32 to 256. Field widths and option layout stay the same. |
| `fs::FatFileSystem` | The 64 KiB range includes space for an extra 4096-byte sector and 129 sector numbers. The media join adds clean flag and timestamp publication buffers. Check storage for enclosing objects. |
| `fs::FilePageCache` | `mark_submitted(u64, u8 = 15)` replaces the one-argument symbol. New `submitted_blocks` returns the sub-block mask. Descriptor flag bits 2 through 5 hold that mask. |
| Native page pool and shared files | Inline range validation and copying. No additional per-file fields. |
| Positioned I/O and housekeeping | Two static 64 KiB staging buffers and up to eight independent housekeeping tickets. New `fs::add_storage_housekeeping`. |

No further block driver interface change is required. The tagged driver must
accept log writes, including isolated FUA when advertised, and poll them
through the same completion path as data. A single-request device can
continue to supply only the synchronous block interface.

## Hosted scope

- `block_sessions_tests.cpp` covers bounds, saturation, partition translation,
  stale and delayed results, FUA and flush exclusion, quarantine and drain.
- The durable `queued` mode reverses completions and reopens the image
  after each completed write and flush of a file extension. It checks
  publication at the commit record, faults each queued operation, refuses
  a partial batch and compares depth one without FUA to depth three with
  FUA. It also exercises overwrite, periodic shutdown, sequential and random
  reads, cache pressure and executable scatter reads. These cuts preserve
  completed whole writes. Torn writes and other survival policies belong
  to the separate durable crash matrix.
- The mapped-files `ahead` mode uses mock translations and a synchronous
  disk. The split syscall model checks a blocked short read across descriptor
  close and counts extra description retains on immediate completion.
- The POSIX ext4 `walks` mode counts provider entries, metadata reads,
  index probes, copies, timestamp decodes and RAM locks. The shared-file
  model bounds frame index work. FAT `metadata` checks device reads,
  invalidation and retry. FAT `queued` checks merging on contiguous
  data sectors and drains late siblings on a failed write. These counts measure work in the model.
- The split dispatcher measures single-byte, 4 KiB and 64 KiB scalar
  pread and pwrite on backed RAM, FAT and ext4. It counts mock user
  copies, provider calls and description retains. It also checks a denied
  second output page and EOF after truncate.
- The durable `metadata-work` mode counts writes, flushes, journal blocks,
  payloads, provider admissions and commits. Standalone mutations include
  an explicit directory barrier. Small-file fsync starts with a dirty file.
  The editor has two barriers. The `install-work` mode creates and fills
  64 files with one final directory sync. The group version joins two
  fsync callers on one outstanding barrier. Each recorded
  completion is a recovery cut. The model also checks a shared error,
  pressure on two devices, a pending FUA and relative access time expiry.
- `directory-work` creates and enumerates 10,000 files, bounds commits and
  directory entries visited, and leaves a clean image for `e2fsck -fn`.
  These are deterministic work counts. Guest instruction counts and
  throughput require separate measurements.

## Guest checks

Boot all ten profiles standalone and consume each matching SDK in
ObfuscationOS. Compare a single-slot driver with a full ring under
sequential and random reads, dirty write-back, sync and shutdown.
Trace queue occupancy, transfer lengths, flushes, errors, DMA lifetime
and IRQ or polling progress. Check restart and replay after power cuts.
Exercise executable loads and shared faults with memory pressure.
Repeat warm pread and pwrite at 1 byte, 4 KiB and 64 KiB for RAM, FAT
and ext4, plus stat and the metadata workloads. Compare sequential and
random throughput during background write-back and concurrent fsync on
slow and fast devices. Measure retired instructions on one
x86_64 CPU in release mode with the same timestamp policy and disk.
Record guest evidence separately in ObfuscationEvidence.

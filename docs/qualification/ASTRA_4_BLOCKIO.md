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
  invalidation and retry. These counts measure work in the model.

## Guest checks

Boot all ten profiles standalone and consume each matching SDK in
ObfuscationOS. Compare a single-slot driver with a full ring under
sequential and random reads, dirty write-back, sync and shutdown.
Trace queue occupancy, transfer lengths, flushes, errors, DMA lifetime
and IRQ or polling progress. Check restart and replay after power cuts.
Exercise executable loads and shared faults with memory pressure.
Repeat the warm 4 KiB pread and stat instruction measurements on one
x86_64 CPU in release mode with the same timestamp policy and disk.
Record guest evidence separately in ObfuscationEvidence.

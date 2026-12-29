# Mounted FAT32 and exFAT profile

`FatFileSystem::mount(device, writable, options)` scans a volume before
returning its root. Keep the provider and device alive for the attachment
and every retained reference. Allocate the provider outside the kernel
stack. Provider storage includes the decoded up-case table, extent pool,
file page indexes and one [64 KiB transfer range](../modules/filesystem.md).
A provider cannot be copied, moved or rebound.

## Operations

Files support read, write, append, truncate, unlink, rename and ordinary
sync. Directories support lookup, paged enumeration, creation, rename
across directories and empty removal. Replacement preserves open references.
Lookup and mutation use UTF-8 components of at most 255 bytes. The codec
rejects overlong UTF-8 and unmatched UTF-16 surrogates. FAT32 long names
share the directory with CP437 short aliases. FAT32 folds ASCII and common
Latin-1, Greek and Cyrillic ranges, leaving other code units unchanged.
exFAT expands the volume's checksummed up-case table and uses it for
comparison and the stream name hash. There is no Unicode normalization.

The root directory label overrides the FAT32 boot label. `set_label` writes
the root label and the FAT32 boot copies. FAT32 labels fit 11 OEM bytes,
exFAT labels 11 UTF-16 units. Metadata exposes access and modification
times. `FatNode::creation_time()` exposes a recorded creation timestamp
separately. Reads leave access time alone. The mount's quarter-hour
offset applies to FAT32 and to exFAT
timestamps without a valid offset. Explicit changes round down to the
medium's granularity. An optional epoch clock supplies creation and update
times. Without a clock new entries start on 1980-01-01 and subsequent
automatic updates leave their times alone. The mount uid, gid and mask set
the required creation attributes. Read-only attributes remove write access.

## Admission and lifetime

Logical sectors are powers of two from 512 through 4096 bytes, each covering
one or more device blocks. FAT32 requires at least 65525 clusters, clean
flags and mirrored operation when two tables are present. Free counts come
from a table scan. Sync writes the count and a search hint to signed FSInfo
records. Invalid hints have no allocation authority. exFAT admits revision
1.00 with one FAT, checks both boot regions and validates the allocation
bitmap, up-case table, file sets, hashes and stream lengths. The bitmap
covers all live runs including the root and both metadata files. Unused
FAT entries in a contiguous allocation have no authority.

The mounted namespace has 128 identities, 8192 adjacent cluster runs in
total, a budget of 16777216 chained cluster visits at admission and 65536
entry slots per directory. Each run claims a disjoint interval. This
bounds cycles, cross-links and aliasing of file data with metadata.
Contiguous files consume one run regardless of size. Their first extension
past the allocation can materialize a chain. A file may allocate space
past ValidDataLength. Reads synthesize zeros there, and a write beyond
the valid prefix zeroes its gap before publishing a longer prefix.
The positioned path handles up to 64 KiB in one provider call, including
unaligned transfers on 4096-byte logical sectors. Cached overwrites use
the tagged block queue where available. They preserve surrounding bytes
and the exFAT stream's valid length. A write into the zero tail goes
through ordinary stream publication even when the read hit the cache.

The VFS name gate precedes the volume operation gate. Checked removal and
rename compare retained identities before mutation. A mismatch restarts
the walk. Unlinked files remain usable while held. Final release consumes
the reference even on a reclamation error. An unexposed identity can be
reused when the references and clusters are gone. Borrowed identities
remain tombstones. Same-CPU gate re-entry returns busy. Other CPUs wait
while servicing interrupts.

## Sync and interruption

The exFAT order assumes atomic device blocks, an exclusively held volume
and a flush that makes all preceding writes persistent before subsequent
writes. Only the main boot flags are authoritative. The driver sets and
flushes VolumeDirty before mutation. It initializes allocation and directory
storage before linking a cluster, then flushes data and allocation changes
before publishing a directory set. New name records precede their primary.
The stream and its checksum change together when they fit a device block.
Across a boundary the driver withdraws the primary, flushes the stream and
publishes the new primary last. A shrink publishes the shorter length,
severs the tail and then frees it. Deletion withdraws the primary before
reclamation. Rename withdraws a replacement and the source before exposing
the destination, so two names never claim the same allocation.

A cut can leave old or new sectors in an overwrite, lose an extension,
remove an entry during split publication, or lose either or both names
during replacement. Losing a directory name can hide its subtree. An
interrupted allocation or release can strand clusters or a chain tail.
A dirty mount verifies all visible sets and their allocation, ignores
orphan stream/name records, tolerates excess chain tails and disables
writes. Unrecoverable structures fail admission. This preserves a
consistent reachable namespace under the stated assumptions. It does
not guarantee leak-free allocation, transaction rollback or an atomic
rename. Check dirty media externally before returning it to writable use.
FAT32 rejects dirty media and mirror disagreements.

Checked removal and rename validate retained slots against the current
parent, long name and short alias under the volume gate. A mismatch
requires a fresh lookup. File growth reuses the mounted run index.
Full-sector overwrites skip reads. A bitmap tracks unlinked slots,
including rename victims and retained empty files that can grow later.
Sync checks these slots before its first reclamation write.

Sync refuses to clear dirty state while an unlinked open file still has
clusters. It retries reclamation that failed before the first free. A
partial mutation or failed device write disables further access. A full
volume or run table is an ordinary refusal: the clusters taken for the
refused change go back, reads and later changes go on, and sync still
publishes a clean volume. Successful sync flushes changes, clears the
dirty flag and flushes again.
`sync_persistent()` remains unsupported.

## Validation

`scripts/test_media.py` exercises independent sparse FAT32, exFAT and
ISO builders, malformed images, wide offsets, cache invalidation, notices,
a seeded file history with a cut after each write and optional independent
formatters. Cuts replay device writes in issue order. The `--foreign-only`
run includes clocked, unaligned 64 KiB overwrites on 4096-byte logical
sectors over both 512-byte and 4096-byte devices. It remounts to check
the timestamp and the bytes outside the transfer. The debug roadmap
model in `tests/kernel/roadmap/network_storage_tests.cpp` exercises the
type-free mount, Unicode rename and FAT32 remount through `kernel_main`.

Run the sparse hosted FAT32 model with
`python3 scripts/test_fat_fs.py --model --output="$TMPDIR/fat-model"`.
It injects seeded read and write faults during release and retry, compares
contents and allocations with a plain byte and cluster model, and checks
both FAT mirrors. It also counts cached reads and writes, injects failures
during range fills and flushes, and drains out-of-order tagged completions.
It remounts the recovered image and runs `fsck.fat -n`
when available. The model uses buffered file flushes.

Run independent hosted interoperability and sanitizer controls with:

```sh
python3 scripts/test_fat_fs.py --sanitize \
  --tools=/explicit/path/to/mkfs-and-fsck-tools \
  --output=/new/output/directory
```

The runner uses xmake, independent `mkfs.fat`, `mkfs.exfat`, `fsck.fat` and
`fsck.exfat`, snapshots source hashes, and preserves command logs. Coverage
includes mounted VFS retained unlink, 512 create/delete reuse cycles per format,
LFN/alias conflicts, remount data, malformed signatures, root cycles, crosslinks,
FAT32 mirror/dirty state, exFAT boot checksum/bitmap, eight write-failure boundaries
per format and a reference-checked contiguous exFAT file. Hosted ASan/UBSan
coverage does not establish guest, physical hardware, concurrent access or
power-loss safety. Guest SDK-consumer acceptance is separate evidence.

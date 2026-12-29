# Astra 4 names and small files

## What to measure

The caller's baseline is a release x86_64 guest on one CPU. The unit is
retired instructions per operation. The comparison uses Linux 6.12 tmpfs and
the kernel's RAM filesystem. The hosted models below count work. They cannot
establish the instruction targets, crash durability or hardware concurrency.

| Operation | Kernel baseline | Linux baseline | Guest acceptance |
| --- | ---: | ---: | ---: |
| Create and unlink | 90,429 | 27,233 | < 38,000 |
| In-place 4 KiB write and fsync | 17,891 | 6,115 | < 9,000 |
| 4 KiB pwrite | 11,736 | 5,743 | ≤ 11,853.36 |
| Open and close | 12,615 | 9,302 | ≤ 12,741.15 |
| Stat | 8,648 | 7,322 | ≤ 8,734.48 |
| Missing stat | 7,135 | 8,104 | ≤ 7,206.35 |

Use the same paths, flags, data, warm-up, iteration counts, CPU and counter
boundaries for the before and after runs. Separate the first allocation
from steady-state overwrites. Check the bytes, resulting names, descriptor
position and return codes as well as the counts. An error path can be cheap.

## RAM work budget

For the 1.5× review, count the variable work per successful operation on a
stable namespace. A name probe means one search for one component. Each
operand needs its own authorization and final identity or absence check.
Count directory records visited, bytes initialized and backing pages touched
separately. Adding a page copy to a lock count would give a misleading ratio.
The table uses ordinary leaf names without interested watches, no concurrent
edit, one filesystem and an already available node slot. It gives a review
bound on these units, not a CPU-time multiplier.

| Operation | Necessary work and implementation | Extra work to distinguish |
| --- | --- | --- |
| Create, close, unlink | One missing probe and one positive probe. The inode owns the original spelling. Allocation initializes owner, mode, timestamps and first hold. Descriptor publication transfers the pending reference. Last unlink with only the checking hold skips alias scanning. | The descriptor still saves one diagnostic path. A crash-free volatile file still needs lifetime, quota and permission accounting. |
| Open and close | One walk, one slot reservation and one retained RAM reference transferred to the description. A normal open never copies the retired description. | The alias slot and parent sequence allow a watch installed after open. A differing hard-link or renamed spelling needs its own bytes. |
| Stat and missing stat | One probe per ordinary component. Locked traversal checks search rights during lookup. Only a successful stat needs the final full metadata and backing extent. | The optional RCU index checks parent metadata separately. Mount transitions and links add their own validation. |
| Mkdir | One missing probe, one inode and one insertion including the parent's link count. | The locked commit rechecks the parent and its permissions. |
| Rmdir | One positive probe and an emptiness test on the child count. Unlink splices both neighbours directly. | Mount protection can walk ancestors of attached mounts. |
| Rename | One source and one target probe. Equal prefixes share the parent walk. Relink the same record, or update its name in place. | Distinct parents, replacement, sticky directories and cycle checks require their own work. A hash collision can extend a bucket walk. |
| Link | One source and one destination probe. The commit checks destination absence and adds a separate spelling and link count. | Extra links use the bounded entry pool. The final symlink remains a symlink. |
| Symlink | One missing probe and one copy of the target to owned storage. | Standalone targets use chunks. Bound storage uses a page held until the last name and reference go away. |
| Readlink | One no-follow walk and one bounded copy of the returned prefix. The RAM provider checks type before copying. | Following a link in another operation requires size and expansion checks and can require an owned final component. |
| Readdir, 1,000 names | A continuous scan visits 1,000 entries, with zero visits to skipped prefixes. Linux needs type and inode only. Each encoded record writes its fields, NUL and alignment padding once. | The hosted bound of 1,500 visits is for a sequential reader. Short buffers can repeat a page suffix. Interleaved readers, seeks or edits can invalidate cursor locality. The actual syscall also validates user memory and emits dot entries. |
| Truncate | One path lookup or an fd pin. The walk's RAM reference transfers to the pending request. Growth initializes the newly exposed range. Shrink releases the removed pages and trims empty index branches. | Mapped pages require revocation or refusal, pinned pages keep their charge, and a parked truncation needs a live alias. |
| First write | Reserve the growth against both quotas before staging. A full new 4 KiB page takes 4 KiB of input and zero bytes of clearing. Partial writes zero the gap and suffix. | An old mapped partial page can contain stores past EOF. Clear newly visible gaps there too. Failure unwinds unpublished frames or retains them for retry. |
| In-place write or pwrite | One user staging copy and one backing copy. A one-page overwrite visits one frame entry under one store hold. Plain copy requires an exclusive unpinned named page without mappings or aliases. | Shared views retain atomic accesses. Sequential writes claim position as well as writer. Linux positioned writes still honor append and the selected offset limit. |
| Fsync | The syscall pin suffices for immediate RAM sync. No continuation, second description reference or traversal of clean files. | Persistent sync on RAM remains unsupported. Device barriers still run on disk filesystems. |

The original unlink paid for all 4,096 possible alias slots. A checked
removal with no other reference and no watches has no alias to update.
The same reasoning applies to both operands of a move. Otherwise a bitmap
selects published aliases. An unwatched original RAM spelling borrows the
retained inode until the first scan. The parent identity, sequence sample
and slot publication remain necessary to close the lookup-to-open race.
Other providers and exceptional spellings still construct identities eagerly.

The default RAM directory uses the list for up to eight names, then a
parent-and-name hash. The hash has 4,096 heads per VFS. Entries have a
previous link, collision link and directory. Every edit changes the revision
and drops the enumeration cursor. A saved list position belongs to one
operation on a retained parent. Check the revision before dereferencing
it, then compare retained identities and check current access at commit.
On a revision mismatch search again. The name gate still gives a conflicting
operation an exclusive attempt after four retries. Optional RCU snapshots
own their name bytes and still retire after the writer locks drop.

One inline named file avoids allocating and retiring a whole object table
on every empty-to-one-to-empty cycle. Larger tables have an unused suffix
and a free list. The table lock already serializes generation, reservation
and occupancy. No per-CPU stash holds a mount charge, a description or a
retired identity. The RAM node reuse hint and grow-on-demand pages remain.
Pool exhaustion, table growth, long chains of hash collisions and cold RCU
builds have costs outside the steady-state counts. Standalone reusable
4 KiB file buffers retain the prepublication clear.

## Disk paths

The admission gap between VFS lookup and provider mutation matters. Ext4
still validates the retained operand against the directory under its gate.
Inside that operation a validated non-inline location survives replacement
and can be used for erase. A same-parent insertion can split the source
record, and expanding an inline directory can move every record. Reload
and search again in those cases. The directory emptiness walk uses the
checked directory blocks. Journal credits, timestamp preparation, link
updates, orphan handling, ordered data, checkpoint and flush ordering stay
with the provider. Ext4 file data, page cache and journal work belong to
the block I/O lane.

FAT revalidates a retained slot, including its parent and folded alias.
It can fall back to searching for the current occupant. The volume gate
keeps the validated chain stable through extension, zeroing and writing.
The dirty marker precedes changes. Allocation clears each new cluster before
linking it. Only exposed old slack needs clearing before size publication.
A full sector can be overwritten directly. Publish changed valid length
after data where required. Shrink still publishes the smaller extent before
freeing its tail. The orphan bitmap includes empty retained files because
they can grow after unlink. Dirty sync checks all outstanding chains for
retained data before any reclaim write, retries failed releases, persists
hints, flushes, marks clean and flushes again. Partial frees remain fatal.
Clean sync still flushes. FAT has no rename, hard links or symlinks here.
Neither provider keeps a cross-call cache of unverified disk positions.

## Locks and SDK

No new lock, rank or gate. The changes to locking are as follows.

- RAM lookup folds search permission into the existing locked probe on
  ordinary mutation prefixes. The existing topology and directory locks
  protect buckets, revisions and cursors. Directory type and inode need
  no child lock while linked. The pool and one node lock cover selection
  and initialization. Standalone buffer reclamation happens before that
  node hold because it can inspect another node.
- Named backing creation reserves and publishes under one shared-file
  hold. Frame validation and exclusivity use one page-pool hold. The store
  still drops its lock for staging and leaves long copies outside it.
- Unwatched checked final removals and moves can skip the notification
  lock. A scanner materializes a borrowed RAM alias under that lock without
  entering a provider. The existing withdrawal handshake covers slot reuse.
- An uncontended single-chunk scalar RAM write publishes the ordinary
  owner under `file_requests` using the syscall pin. Stop admission,
  position and writer gates, removal and successor wakeups still apply.
  Contended or deferred calls use the existing continuation. Immediate
  RAM sync needs no request lock. Disk gate and journal locking are unchanged.

Exported layout changes include `RamNode::Child`, `RamNode`, the VFS node
and link pools, bucket heads and private resolution record, `ResolveContext`,
`notify::Alias` and derived or embedding records including `PathAlias`,
description pages and pending truncations. `SchedulerState::FileOpen` loses
its temporary diagnostic path. `SharedMemoryFiles` changes its slot record,
inline storage and free-list state. `FatFileSystem` adds four orphan words.
Embedding scheduler, runtime and kernel objects can change size. The hosted
x86_64 RAM node is 872 bytes, four per 4 KiB growth page.

`FinalComponent` and `DirectoryReadIntent` gain trailing values.
`create_file`, directory enumeration and `NativePagePool::referenced` gain
optional arguments. RAM, FAT and ext4 private helper signatures change.
No new virtual dispatch or module ABI number change. Regenerate the SDK
for each architecture and mode and check the paired OS consumer at merge.

## Checks and remaining evidence

- `test_ram_directory.py` covers both index settings, per-operation probes,
  name copies, timestamps, credentials, cold watcher work and the 1,000-name
  cursor including edit invalidation. `test_ram_name_races.py` exercises
  stopped commits and overlapping changes against a serial model.
- `native_shared_files_tests.cpp` counts backing holds, frame visits, plain
  copies and bytes cleared. `native_shared_file_posix_tests.cpp` exercises
  description, link, mapping and quota lifetimes through POSIX.
- `test_linux_inotify.py` covers late watches, ext4 replacement and erase
  searches, FAT case folding, retained growth and clean barriers.
  `test_fat_fs.py --model` checks sector work and failed reclamation.
- `test_linux_directory.py` covers target-endian records, padding, cookies
  and short copies. `test_split_file_io.py` checks scalar writes, sync,
  request and reference counts, faults and continuation ownership.
- `test_checked_vfs.py` checks pending truncate ownership alongside
  fallible provider cleanup. The `walks` case of the POSIX ext4 truncate
  model checks block-backed erase and counts ordinary and relative paths
  to RAM through an ext4 prefix.

The caller owns the ten profile builds, standalone boot, guest measurements,
SDK integration and disk crash/recovery runs. Include FAT32 and exFAT,
legacy and durable ext4, inline conversion, indexed splits, rename across
parents, an open deleted file and failure at each flush boundary. Verify
the post-recovery namespace and bytes. Keep qualification receipts in
ObfuscationEvidence.

# File System

`ok::fs::VirtualFileSystem` provides a bounded mount namespace over the runtime
`Node` interface. Its initial RAM tree contains `/dev` and `/tmp`; an OS boot
extension can mount a device-backed root before native `/init` starts. The
kernel owns filesystem mechanisms, while ObfuscationOS owns external block
drivers, disk-image creation and root-selection policy.

## VFS and file semantics

The mount table holds eight roots. The namespace gate protects the root
mount ID and a bitmap of attached slots. Walks visit only attached slots.
The last operation to leave wakes only queued waiters, tracked separately
from ready tickets under the VFS bookkeeping lock.
Lookup handles `.` and `..` during the walk. It crosses a mount at the
covered node in its parent mount, so `/mount/../tmp` resolves through the
parent namespace. Borrowed, owned and RAM mounts reject an attached path or a
resolved mount root with `busy`. This includes FAT case variants and 8.3
aliases. The same provider can still be mounted at distinct points.
Removal and rename protect covered directories and their ancestors through
every alias. Each mount supplies its own ancestor walk up to the local
root. A quarantined ext4 volume does not prevent changes on a separate
FAT volume, even when one attachment of that volume is under ext4.

The VFS registers a provider device number when it publishes the first
mount of that provider. Failed attempts consume neither registry capacity
nor numbers. Detach keeps published identities for the VFS lifetime.

Lookup, creation, directory listing, removal, metadata,
read/write, truncate, rename, hard links and sync delegate to the selected filesystem's nodes.
Mounted nodes are not cast to `RamNode`. The kernel can detach an owned mount. Detach
of cached ext4 flushes mapped data and returns EBUSY while a mapping
still holds the filesystem.

The kernel `DeviceFileSystem`, which ObfuscationOS mounts at `/dev`, provides
`null`, `zero`, `full`, `random` and `urandom`. The links `fd`, `stdin`,
`stdout` and `stderr` point to `/proc/self/fd` and entries 0, 1 and 2.
They need procfs. The terminal nodes are `tty`, `console`, `ptmx` and
the `pts` directory (listed once `attach_terminals(vfs)` links it to the VFS
terminal namespace). `Node::terminal_node()` identifies terminal nodes, which
an open converts into terminal descriptions; device nodes report their own
number through `Attribute::special_device`. See the
[terminal contract](tty.md).

Retained directory handles carry the mount identity as well as the node. This
keeps separate mounts of one filesystem distinct when reconstructing cwd/dirfd
paths, resolving `..` and rejecting cross-mount rename/link operations. Boot
root selection explicitly rebinds the kernel service cwd to the selected root;
ordinary covered directory handles remain unreachable by pathname.

Linux and native path arguments, including both rename paths, use checked
copies of at most 256 bytes bounded by the current page and remaining space.
A refused range is retried in smaller pieces.
A copy may include bytes beyond the terminator on the same page. A NUL
ends the walk before the next page. Both pathname boundaries report
ENAMETOOLONG if no NUL appears in the first 4096 bytes. Other native strings
retain their own limits and overflow status. Native dispatch clears only the
admitted output range. An open has no output buffer to clear, and stat
clears the size of its ABI record.

Short paths fit inline. Longer arguments, pending expansions, reconstructed
working directories and saved requests borrow one of 64 buffers of 4096
bytes each until completion or cancellation. Exhaustion returns ENOMEM.
Providers with only a by-value file read use eight shared slots for link and
executable reads. A process retains a directory handle and reconstructs its
name on demand for getcwd. The diagnostic path recorded at chdir or
fchdir serves [procfs](procfs.md) without a nested namespace walk.
Mount paths use the same 4095-byte limit. The native mount snapshot record
can hold 255 bytes and returns ENAMETOOLONG for a longer path. The internal
snapshot also identifies the filesystem type, read-only mode supplied at
attachment and a covered RAM root. These fields do not change the native
mount-info record. Unix socket
addresses still have the separate `sun_path` bound. ELF interpreter paths
use the pathname limit. The script interpreter line remains 256 bytes.

Symlink creation returns the provider's publication status without looking
up the new name again. A concurrent unlink cannot turn that success into
a missing-name error. Releasing the retained parent can still report a
cleanup failure.

The resolver reads the caller's pathname view until a symlink requires
expansion. It advances past separators once and keeps the original suffix
for the expansion length check, including repeated and trailing slashes.

A successful open transfers the pending description reference to its
reserved descriptor slot. If publication fails the opener still owns the
reference. Deferred truncation keeps it in the request until completion
or cancellation. A pending path truncate takes over the retained RAM
node from the walk. Other providers keep the explicit path cleanup check.

The pending description receives its diagnostic path directly. An ordinary
nonexclusive create uses one walk for an existing node or a missing target.
It follows a final link unless the caller selected `O_NOFOLLOW`. A conflicting
creation can still restart the walk. An exclusive create of an ordinary leaf uses the no-follow creation walk
after reserving the descriptor. Special components, trailing separators and
deferred creation retain the preliminary lookup. Rename shares the retained
parent for identical prefixes with ordinary leaves, matching roots, starting
handles and search credentials. Both parent access checks still run. Mount
protection skips non-directories in the local RAM pool, including replacement
targets. Only directories can cover a mount or be an ancestor of one.

`FileSystemMode` records the configured stack rather than performing a mount:

- `ram_only`: the initial built-in VFS tree.
- `ext4_read_only`: the existing read-only ext4 profile label.
- `ext4_read_write`: writable ext4.
- `ext4_journaled`: journalled ext4. See the mount options below.

Metadata carries Unix type/permission bits, uid/gid, link count, block size and
allocated block count. The POSIX service checks effective uid/gid permissions;
create and removal require write/execute access on the parent directory. `/tmp`
is initialized as `01777`.

The RAM filesystems of a VFS share at most 4096 nodes (`max_ram_nodes`). The
first 512 (`built_in_ram_nodes`) are part of the VFS. Once the runtime has
bound its [storage](#contents-of-ram-files), more come one page at a time, and
these pages stay until the VFS goes away. A directory holds as many names as
there are nodes. Its entry is a list record embedded in the node, and only a
further hard link takes one of 64 pooled records. The primary entry can read
the inode's original name directly. Renames and additional links store their
own names. A VFS-wide table of 4096 buckets links entries by parent and name
under the topology lock. Directories of up to eight entries use their list
for lookup. Longer ones search the bucket and verify the parent and full name.

RAM enumeration remembers one list position per directory. A short output
buffer can resume by walking back within the last page. Any edit invalidates
the position. Cookies still count entries, so interleaved readers and edits
can cost an extra walk. Linux getdents64 asks RAM for only the name, type and
inode. The ordinary listing interface still returns full metadata.

Each new RAM symlink owns a storage page through its last name and
reference. Before the page provider is bound, standalone targets own
chains of 512-byte chunks, one chunk available per built-in node. These
targets never take a regular file buffer. A standalone writable regular
file takes one of 48 buffers of 4096 bytes and cannot grow beyond it. A reusable node
can keep its buffer for the next user. Configuration clears it once before
publication, including when it came from another node.

Allocation starts at the last released node, or behind the last one it took,
and wraps once through the pool. This hint owns no reference.
Exhaustion of any of these is ENOSPC, as on tmpfs, and `statfs` (`df -i /tmp`)
reports the free nodes and blocks. The boot archive may take at most
`built_in_ram_nodes - ram_runtime_reserve` (256) nodes and is refused at boot
beyond that, so that userland keeps room for sockets and runtime directories.
Until ABI97 the tree had 128 nodes of 3320 bytes: the OS compositor fixture's
105 archive entries and the boot-time nodes filled it exactly, and `mkdir`
failed with ENOMEM. RAM and FAT accept names up to 255 bytes. SimpleFS
retains its 31-byte on-disk field. Lookup and creation return ENAMETOOLONG
for longer components. The boot archive parser treats a component over 255
bytes or path over 4095 bytes as malformed input and returns EINVAL.

`statfs` of `/dev`, `/proc` and `/sys` gives their Linux type numbers and
no blocks. A path that ends in the root, `.` or `..` names a directory that
exists: making it is EEXIST, `unlink` EISDIR, `rename` EBUSY, and `rmdir`
EBUSY, EINVAL or ENOTEMPTY in that order. `poll` finds regular files,
directories and devices such as `/dev/null` always ready, and `epoll_ctl`
refuses them with EPERM, `/dev/random` too, which Linux accepts.
[file_answers.c](../../tests/linux/file_answers.c) compares these answers
with Linux.

## RAM timestamps

A RAM node carries the epoch time of its creation, its last change of contents
or entries, and its last inode change (mode, owner, link count or name), read
from the clock the runtime installs with `VirtualFileSystem::set_ram_clock`.
Nodes made before that clock exists, or while no epoch time is known, report
zero. Reading never changes the access time. `utimensat` sets both times.
Without them a Linux program could not `stat` anything under `/run`: the Linux
encoder refuses times of unknown origin.

## Retained RAM lookup

The built-in RAM tree and owned RAM mounts, including `/dev/shm`, support
an optional positive directory index. DeviceFileSystem has its own implementation.
Namespace admission protects the built-in RAM root. A walk can borrow
it until the first step, retaining it if the walk returns the root itself.
Direct borrowed `RamNode::lookup()`, dot components, symlinks, misses and failed validation use the locked path.
The borrowed `VirtualFileSystem::lookup()` walks retained components that
can use the index before exposing the final identity.

A retained lookup in the local RAM pool returns the child type under the
child lock on both paths. The default locked lookup checks search permission
inside the directory lookup, including on ordinary mutation prefixes.
Stat and open query full metadata once on the final file. The final parent also supplies the
inotify rename count before looking up the name. The indexed path checks
parent metadata separately before the optimistic lookup. It uses 2, 4
and 7 full queries at depths 1, 3 and 6. POSIX stat holds one namespace
admission through resolution, final metadata and release. Each access
decision takes both effective IDs from one snapshot.
Symlinks still need a size check. Other providers keep their checked child metadata query.

The first build takes eight successful non-symlink component lookups without
an entry change. An entry change resets partial progress. If the index served
an ordinary read, invalidation restores the threshold to eight. Otherwise
invalidation doubles it up to 128. Mutation hits alone do not cancel this
backoff. Reusing the node for a new directory also restores the initial
threshold.

At the threshold the locked walk tries to build an immutable hash table
in a reserved slot.
It copies names and inode numbers under the directory and node locks.
Entries point into 2304 bytes of immutable name storage in the same slot.
A directory whose names do not fit stays on the locked walk. A failed
try-lock, foreign child or pool pressure also leaves the directory uncached. A
reader searches under [RCU](rcu.md), tries the parent lock, rechecks the
publication and parent inode, then tries the child lock and validates the
inode before retaining it. No stale reader can touch a reused slot through
an invalidated index. The guard ends before fallback or further traversal.

During an entry change, successful intermediate lookups can warm stable
ancestors. Final lookups, including destination and victim checks, do not
advance construction. This also applies to the hard-link source and the
initial lookup and retry of an `O_CREAT` open, even when the file exists.
Mutation intent is independent of symlink policy. Hard links retain the
final symlink itself and open still honors `O_NOFOLLOW` and `O_EXCL`.
Mutation walks can try the parent lock before loading and searching a published
table for an ancestor. This keeps it alive without entering RCU for each ancestor. They use
the same inode and reference checks and fall back to topology on contention.

The final lookup for a local RAM edit records a list position or absence
and the retained parent's revision. Commit can reuse it while the revision
matches. An intervening edit forces a fresh search under the directory lock.
Access checks and comparison with the retained victim still run. Creation
initializes the inode, mode, ownership, times and first reference together.

Every entry change clears the publication before editing the list, once its
entry and access checks have passed. A repeated walk after a name conflict
uses these lookups again, and the commit compares the retained nodes, so an
index never decides which node a change applies to. Rename
holds both directories across both invalidations and the move. New walks
rebuild only after the directory warms up again. Reconfiguration drops any
index on the reused node. Read-only replacement preserves the regular
file's identity. The old index is queued after releasing the writer locks.
Callbacks return only global storage, so mount retirement and VFS teardown
need no callback into dead nodes. One pool of 32 slots covers all VFS
instances, including construction and pending callbacks. Slots include
the retirement head and are bounded by 4096 bytes each. At 24 charged
slots optional builds stop until a slot is released. The maximum slot
charge excludes the pool lock, counter, occupancy map and pool padding.

`scripts/test_ram_directory.py` exercises retained lookup with simulated
CPU identities, forced interleavings, concurrent writers and readers,
mount retirement and pressure with a held reader. It reports both the
full pool size and maximum slot charge. The direct VFS model starts with
four uncached RAM ancestors and counts lookup topology acquisitions over
32 create, rename and unlink cycles without preliminary reads. It then
repeats 32 cycles per case with zero, seven or eight reads of a stable
sibling before each mutation. A barrier after each mutation isolates the
work from pool pressure. The model counts builds, invalidations, callbacks
and sibling locks per mutation. RCU hits and lookup topology counts cover
just the mutation walks. Separate cases measure rebuilding after ordinary
hits, hard-link source resolution and POSIX `open(O_CREAT)`. Opening an
existing file leaves the entry unchanged, so that case follows the open
with a creation to count any retirement.

### Measuring RAM lookup

The default is locked lookup (`--ram_directory_index=n`). Opt in with
`--ram_directory_index=y`. Both use the same node layout and admission.
After runtime checks are armed, debug builds count ordinary retained RAM
components per CPU. The runtime interrupt report prints cumulative
`OK_SMP_RAM_LOOKUP` totals and the `indexed` setting. On 32-bit profiles
the owner increments a high word on carry. A sequence counter lets a
report retry if it overlaps the carry.

| Fields | Population |
| --- | --- |
| `components`, `ram_topology` | Ordinary RAM lookups and their topology acquisitions, including misses |
| `eligible`, `eligible_topology` | Successful non-symlink components and their topology acquisitions, including cold and refused indexes |

A fallback takes one topology hold across node retries. Both pairs include
retained components of borrowed VFS walks and mutation walks according
to the populations above. They exclude direct borrowed node lookups, dot
components and the locks that commit mutations. Compare deltas of
`eligible_topology / eligible` for matching warm runs. The separate
`OK_SMP_LOCKS` total includes non-lookup acquisitions. Compare throughput
and mutation cost in release builds without lookup counters.

## Names, directory pages and sockets

Pathname components and directory entries hold up to 255 bytes
(`max_name_length`, Linux `NAME_MAX`); each filesystem refuses names beyond
its own limit with ENAMETOOLONG. The ext4 block writer stores the full 255
bytes (lookup,
create, rename, link, unlink, readdir, htree and the durable writer's
directory entries; statfs reports `name_max` 255). Before
`fix/ext4-names-and-sockets` the single constant `max_path_segment = 32`
(`include/ok/fs/vfs.hpp`) capped every component at 31 bytes in the VFS
parser and the ext4 provider.

`DirectoryListing` is one page of `directory_listing_capacity` (32) entries
of 255-byte names, 12.6 KiB, near the old 64-entry, 31-byte page (10.5 KiB),
because getdents and the providers keep a page on the 64 KiB kernel entry
stacks. Directory streams start at `Node::list_from(0)` and commit the
provider's `next_directory_cookie` after each complete entry. RAM, FAT and
ext4 advance by index. [Procfs](procfs.md#nodes-and-ended-processes) resumes
by PID. Devfs and sysfs directories fit one page (static assertions).
`Node::list()` of a larger directory fails with overflow.
`VirtualFileSystem::list(path)` returns the first page. The rescue shell,
the rescue file manager and the OS system GUI show at most 32 entries of a
directory.

RAM unlink, rmdir and rename act on the entries the VFS checked or start
again. After four conflicts the fifth attempt excludes other RAM name
changes. This includes rename on a RAM tree mounted through another VFS.
Creation returns its own file even if its name is gone already. Nothing is
created in a removed directory. A page of a directory is one consistent
state. RAM creation, hard link, removal and rename check parent write and
search access again at commit for callers subject to permission checks.
Removal and rename also use the current owners and sticky bits. See
[locking](locking.md).

The VFS passes both retained entries (including an absent destination) and
both resolution contexts to `Node::rename_checked`. Providers must verify
the entries and permissions while committing. A provider with only the
direct, name-based `rename` returns `Status::unsupported` through the VFS,
which the Linux syscall interface maps to ENOSYS. Both ext4
providers verify the inodes and parent access under their own serialization.
A changed entry restarts the VFS walk. After four conflicts the fifth
attempt excludes all RAM, ext4 and FAT name changes. The mounted metadata
provider still requires a free destination for a cross-directory move
and returns EEXIST if the checked destination exists.

Unlink and rmdir pass the retained victim to `Node::remove_checked` outside
the local RAM pool. Both ext4 providers and FAT compare it with the live
entry under provider serialization before any write. A replacement restarts
the walk as for rename. FAT creation, removal and rename take the name gate.
At commit, ext4 and FAT return ENOTEMPTY if a directory has children,
even if it grew after inspection or spans multiple listing pages.
Mount protection still returns EBUSY.
Providers with only name-based removal return ENOSYS through the VFS.
For checked callers, ext4 also verifies parent write and search permission
at commit for creation, hard links and removal where supported. Removal
checks sticky ownership against the current victim.

[Named FIFOs](../abi/linux-pipes.md) use the retained RAM or ext4 inode as
the identity of a live pipe. The directory reports `DT_FIFO`. An ext4 FIFO
has mode `S_IFIFO`, directory entry type 5 and no data blocks or extent
header. Orphan cleanup releases it without resizing a data fork.

AF_UNIX pathname sockets bind in the RAM namespace and, with the durable
ext4 writer, on ext4: `bind` creates a socket inode (mode `S_IFSOCK`, directory
entry type 6, no blocks, no extent tree and no flags, as Linux and e2fsck
expect of a special inode), the binding retains the ext4 node (stable while
retained, so `connect` finds the listener by identity), and the binding's
release releases it like any retained path, outside the scheduler's
`ofd_table` lock. Rename preserves the socket identity within a directory
and across directories on the same mount. It may replace another
non-directory, whose open references keep the old inode alive.
`unlink` removes the inode like a blockless file. The read-only and
non-durable ext4 profiles and the mounted-metadata lane refuse socket
creation (EOPNOTSUPP). The [mounted metadata provider](ext4-storage.md)
accepts names through 255 bytes in its namespace plans.

Linux `mknod` and `mknodat` create regular files with a zero type or
`S_IFREG`, and FIFOs with `S_IFIFO`. Both apply the caller's umask.
`linkat` with `AT_EMPTY_PATH` and an empty source pins the open node
through the link, even after rename. The node must still have a link
and the effective user must own it or be root. Ordinary directory and
mount restrictions still apply. A no-follow mode change on a RAM symlink
returns EOPNOTSUPP.

For `utimensat`, two omitted fields succeed without looking up the
target. A non-owner with write access can set both fields to now.
Selective updates and explicit times require the owner or root.
An empty string with `AT_EMPTY_PATH` targets a descriptor (including
`O_PATH`) or the held working directory for `AT_FDCWD`. A null path
requires an ordinary descriptor with zero flags.

Overwrites preserve bytes beyond the written range, zero-length writes preserve
file size, reads beyond EOF return zero, and extension fills holes with zeros.
`O_TRUNC` and whole-file replacement explicitly truncate. File vector I/O
checks the array, aggregate size and address bounds up front. Reads touch
only the returned bytes. Writes gather at most one staging buffer per step.
A fault at a vector or page boundary returns the transferred prefix, or
EFAULT before progress. Only that prefix advances the shared offset.
Positioned transfers preserve it unless the v2 caller selects the shared
position.

Scalar positioned I/O checks the requested address bounds once. For a
chunk within one ext4 cache page the mapped-file and provider gates
cover the cache lookup and the user copy. The architecture checks the
live permissions of each user leaf. On x86_64 it checks both leaves of a
split range before changing either. Other backends stage split ranges.
If the fast copy refuses the range, the gates open before user access
resolves a fault. The staged transfer counts accessible bytes up to the
faulting page, including when a write must wait for a checkpoint. A
fault on the first byte returns EFAULT. Append, inline data, writes
across a gap, chunks spanning cache pages and reads with a live mapped
file overlay use the ordinary provider path. Descriptor writes still
update mapped views under the same gate.

`fsync` and `fdatasync` reach the node's synchronization operation. RAM nodes
have no persistent backing. The runtime uses its current description pin for
the immediate RAM sync. A persistent sync still fails as unsupported.
Durable ext4 can [split automatic commits, truncate and sync](ext4-storage.md#split-checkpoints-on-a-durable-mount)
and waits for device FLUSH. Long file transfers use [scheduler
continuations](scheduler.md#file-syscall-continuations).

## Page cache

`fs::FilePageCache` (`ok/fs/page_cache.hpp`) holds the page-sized contents of
one file and is owned by its VFS node. `Node::page_cache()` exposes it and
returns null for providers without mapped-file support. Only writable
durable ext4 with page memory supplied at mount currently opts into mapped
access. Removable media use the same cache internally for clean reads.
A frozen mount stops exposing its caches. The cache
stays under provider control. It never performs backing-store I/O itself.
Procfs sums per-CPU changes in the numbers of cached and dirty pages.
Submission alone leaves the dirty count unchanged. Cleaning or discarding
a dirty page removes it from that count. Truncation also records the bytes
of discarded dirty pages on the issuing CPU.
The [shared mapping contract](memory.md#ordinary-shared-files) uses a
native frame for each mapped page and the provider's ordinary write path
to transfer changes to its storage cache.

Pages are frames of kind `page_cache` from the kernel allocator, charged to the
cache's page account; the sorted page index grows through the kernel slab and
is charged to the cache in bytes. A dense hit checks the index at the
page number directly. Sparse ranges retain the sorted search.
Only an incomplete, unpinned clean fill can be discarded by
`discard_fill`. Per-page state is the frame's descriptor:
uptodate, dirty and submitted flags and a pin count for mappings and in-flight I/O.
A submitted page stays dirty until the provider marks it clean. A new dirty
mark cancels the submission even when the page was already dirty.
`obtain()` returns an existing page or a new zeroed one that is not uptodate;
only an uptodate page can become dirty; `next_dirty()` walks dirty pages in file
order for write-back, which then marks them clean. `evict_clean()` releases
unpinned clean pages, `truncate()` drops pages past a new end and refuses while
one of them is pinned, and `clear()` (node retirement) refuses while any page is
pinned or dirty. The allocator can evict clean, unpinned pages under
pressure. With [memory pressure](memory-pressure.md) enabled, hits get
one second chance and the allocator requests a page count. CPU 0 can ask
the existing checkpoint to run early. Only completion clears dirty state.
During an ext4 operation the allocator records a request for
the provider to evict eligible pages at handoff. Clean pages remain
reclaimable between checkpoint steps. Standalone serialized users pin
a page to keep it across an allocation. The hosted
suite is `scripts/test_page_cache.py`; the debug test point
`memory/discovered-ram-frames-and-objects` also drives a cache over real guest
RAM on every profile.

## Removable media

`probe_volume(BlockDevice&)` in `ok/fs/volume.hpp` reads at most 66 device
blocks of 512 to 4096 bytes. It checks the boot sector and volume geometry
for FAT32 and exFAT, the ext4 superblock and extents feature, then up to
64 ISO descriptors starting at byte 32768. Probe neither writes nor follows
allocation pointers. A match selects the parser. Only that parser can admit
the volume.

`mount_volume(device, providers, writable, options)` uses this probe when
the caller has no type. It defaults to read-only and returns the provider
root for VFS attachment. Supply the candidate providers in `VolumeProviders`
and keep the provider and block device alive for every reference. Each
provider mounts a whole device or an already bounded partition. The OS
chooses the device and the attachment path. A writable ISO request fails.
The ext4 branch uses the existing ext4 mount contract.

FAT and ISO use `MediaOptions` for uid, gid and a permission mask, with
defaults of 0, 0 and 0022. Files start at 0666 and directories at 0777.
Read-only media and file attributes remove write bits. Rock Ridge PX
permissions pass through the mask with write and special bits removed.
The mount owner applies even to a Rock Ridge disc. Attributes report
provider-local inode numbers, 512-byte block counts and available times.
FAT uses the VFS name gate, retained identity checks and notification
commit for create, remove and rename. Open files survive replacement.
Case and short-name aliases follow the moved identity. Descriptor reads
and writes use the ordinary VFS notification path.

With a supplied memory manager or the registered storage page allocator,
each volume charges up to 64 clean file pages. The provider gate covers
fills, reads and invalidation. While it is held, the volume is marked busy
under the reclaim lock, so another CPU cannot evict a page being copied. FAT writes through and clears a file's pages
before modifying it or reusing its identity. Reads can bypass the cache on
allocation failure. Neither provider advertises shared mappings. The
`Node` operations `size64`, `read64`, `write64` and `truncate64` keep offsets
and lengths wide on 32-bit profiles. Other providers reject unrepresentable
requests before forwarding to native-width operations.

### FAT32 and exFAT

The [mounted FAT profile](../fs/FAT_MOUNTED_PROFILE.md) gives the admission
checks and write ordering. Logical sectors range from 512 to 4096 bytes.
The provider records adjacent clusters in runs and validates ownership
before accepting mutations. UTF-8 components can occupy 255 bytes.
FAT32 uses UTF-16 long names and CP437 aliases. exFAT hashes and compares
UTF-16 code units with the volume's checksummed up-case table. Reads after
ValidDataLength return zeros even for allocated clusters. Extension of
a contiguous file can convert it to a FAT chain. A dirty exFAT mount
provides a checked read-only view. Unreadable structures fail mount.

### ISO 9660

`IsoFileSystem` reads single-volume non-interleaved media with 512, 1024 or
2048 byte logical blocks. The reader compares both byte orders of numeric
fields, bounds all extents against the volume and device, and follows
successive file sections in record order. Plain names retain their case
and lose a numeric version suffix and empty extension. A primary tree
with SUSP SP takes precedence over a Joliet tree. Joliet identifiers use
big-endian Unicode. Rock Ridge NM, PX, TF, SL, CL, PL and RE provide names,
modes, timestamps, symlinks and relocated directories. Unsupported special
files and encoded file contents fail admission.

The scan uses a queue of at most 256 identities, 1024 extents, 16 KiB of
link targets and 65536 directory sectors. It rejects repeated directory
locations, unmatched parents, unfinished multi-extent files and malformed
records. A system-use chain has at most eight continuations of 4096 bytes
each. Unsupported media cannot trigger recursive traversal.

The format references are Microsoft's [exFAT specification](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification),
[FAT specification](https://www.linloir.cn/assets/os-journal-vol-4/fat_specification.pdf)
and [Joliet specification](https://pismotec.com/cfs/jolspec.html),
[ECMA-119](https://ecma-international.org/publications-and-standards/standards/ecma-119/)
and [IEEE P1282](https://bitsavers.org/projects/cdrom/Rock_Ridge_Interchange_Protocol.pdf).
The [CP437 mapping](https://www.unicode.org/Public/MAPPINGS/VENDORS/MICSFT/PC/CP437.TXT)
defines the short-name repertoire.
`scripts/test_media.py` builds sparse byte images and replays ordered device
writes in a hosted model. Installed formatters add interoperability checks.
This model cannot verify controller flush behavior or guest execution.
A FAT, exFAT or ISO 9660 volume waits while another volume owns the slots of
a [shared queue](drivers.md#shared-slots).

## Device-backed ext4

`ok::fs::Ext4FileSystem` mounts a `driver::BlockDevice`. Start in
`src/fs/ext4_fs.cpp`. Both writable profiles support symbolic links,
hard links, ordinary file I/O, directory changes and retained unlinked
inodes. See [ext4 storage](ext4-storage.md) for the exact feature masks,
geometry, mutation limits and recovery rules.

The legacy writer clears the clean bit before mutation. An interrupted
write can require offline repair. The durable writer uses a journal,
ordered data and checkpoints. It supports indexed directories, metadata
checksums, 64-bit descriptors and orphan recovery within its limits.
It keeps the recovery marker while an open orphan needs reclamation.
Check persistence across reboot separately from hosted disk models.

## Earlier storage foundations

`ok::fs::SimpleDiskFileSystem` remains a separate flat filesystem over a
512-byte-sector `BlockDevice`: block zero is its superblock, blocks 1–4 hold a
fixed directory table, and file data uses contiguous extents. It supports
create/unlink/list/stat and whole-file reads/writes with Unix-style metadata.
The standalone kernel exercises it with RAM-backed devices. Those tests do not
demonstrate persistent access to an attached QEMU disk, and SimpleFS does not
provide the distribution's mounted writable root.

`ok::fs::Ext4Volume` remains a separate read-only metadata/block reader. It
validates the superblock and reads raw blocks from an image span or block
device; inode traversal and writable VFS nodes are implemented by
`Ext4FileSystem`, not by this older reader.

## Shared memory directory

After root selection the kernel mounts a root-owned RAM filesystem at
`/dev/shm` with mode 01777. Devfs provides the empty mount point.
ObfuscationOS must supply that directory when it supplies its own
`/dev`. If a foreign namespace lacks the mount point, boot continues
without the mount and logs one `OK_SHM skipped` line.

Only the kernel's bare RAM root with its own uncovered `/dev` creates
a missing directory. The exclusive namespace gate protects the free mount
slot through creation and attachment. A failed attachment removes the new
directory. Shutdown detaches the mount after draining process resources.

## Cached reads and stat

For file reads `Node::read_chunk` takes a caller-owned kernel span. RAM and
ext4 and FAT nodes fill it directly, including on cache hits. Other providers can
use the default adapter for a by-value `FileBuffer`. On an error the caller
discards the chunk. A user copy can fault, so positional I/O stages a chunk
before committing a write or publishing a read.

`Node::read_positioned` normally checks metadata before reading. RAM,
ext4 and FAT validate nonempty reads inside the same operation that
copies the bytes. Empty requests still check metadata and reject
directories. For stat, ext4 and FAT opt into reusing the last component's
checked metadata during that walk. A mount crossing discards it. Symlink
expansion, search permissions and retained-reference cleanup still apply.

A scalar positioned transfer can stage up to 64 KiB for providers that
opt in through `positioned_range()` and for native shared files. Two
nonblocking staging buffers bound this memory. Contention, append and
unsupported providers use ordinary 4 KiB chunks. On a failed copy spanning
user pages, staging retries up to each page boundary. A parked write
retains the short count even when more than 4 KiB succeeded. Resuming
the checkpoint cannot consume a newly accessible suffix.

FAT32 and exFAT keep one range of up to 64 KiB under the volume gate.
The key includes the node and a 64-bit offset. A contained read skips
the device and allocation chain. A read miss, write, truncate, rename
or removal drops the key before changing the range or its identity.
Only a successful transfer can publish it again.

A contained overwrite within the valid prefix reuses complete logical
sector images, including both edges of an unaligned range. The mounted
chain supplies sector addresses even for contiguous exFAT files and
page-cache hits. The provider keeps clean flag sectors and, with a clock,
the directory bytes needed to publish a timestamp without device reads.
Extending the valid prefix still zeroes the gap and publishes the stream.
FAT translates adjacent logical sectors to device blocks, splits runs at
the tagged queue's byte limit and drains all submissions under the gate.
Without room for one sector it uses synchronous writes.
The [ext4 read window](ext4-storage.md#sequential-reads) uses charged
file pages shared by reads, executable loading and shared mapping fills.

## Contents of RAM files

RAM nodes inspect the backing handle and copy inline data under one
node lock. A backed read releases that lock before entering storage.
A non-append descriptor write holds the backing through its description.
It samples the explicit timestamp generation before copying, then locks
the inode once to update ctime and, if the generation still matches, mtime.
Shared-memory reads and in-size writes up to 64 KiB resolve each frame
once and validate the entire range in one page-pool hold. Exclusive
frames without mappings, pins or aliases use bulk copies across contiguous
runs. Shared views keep their atomic access rules.

When the native runtime mounts /dev/shm, it also binds the storage of every
RAM filesystem of the VFS. From then on each new regular file, in `/tmp` and
`/run` as well as in `/dev/shm`, gets a shared-memory file from the native
memfd store. The runtime binds the page pool and registers the store with the
scheduler before mounting. The boot entropy hook can create and size files on
the mounted tree. The RAM inode supplies the name, owner, mode, timestamps and
link count. A write or truncation sets the times. A store through a mapping
does not. Directory listing,
exclusive creation, sticky-directory checks, hard links and rename use the
usual RAM paths. All opens share the same contents and size. Truncation,
positioned I/O and append operate on the backing file. F_GET_SEALS returns
F_SEAL_SEAL (1), as on Linux tmpfs. Further seals are refused.

The store can hold a single named file inline. It uses a free list and
an unused suffix in larger tables. A reservation, open file or pending
retirement keeps its slot occupied. The last release returns the table pages.
An empty file uses no payload frames or index after retirement completes.
Growth adds [index pages](memory.md#linux-file-mappings) individually and
preserves existing mapped frames and alias counts. A failed allocation
leaves the old size and bytes intact. Growth fills each private new frame
from the write and zeroes all remaining bytes before publication. It also
clears the newly exposed gap in the old partial page,
even if a mapping wrote past EOF. A positioned write beyond EOF leaves a
zero-filled gap. A zero-length append leaves the description offset unchanged.
A hole punch on a memfd or a page-backed RAM file releases each whole
page with no aliases or pins. Partial pages and pages still in use are
zeroed in place. Reading a hole returns zeros without allocating a frame.
A write, reservation or mapping restores zeroed backing as needed. The
logical page count still bounds mappings. The allocated count in stat
uses 512-byte units and excludes holes. Statfs
reports one budget for all RAM filesystems, half the managed native frames in
4096-byte blocks, with the RAM node limits. Unlink or rename over the last
name preserves the data and its charge through the last open reference and
[mapping](memory.md#linux-file-mappings). A pinned frame still counts
against the mount until the pool frees it. Recreating the name creates a
different file. Shutdown detaches the mount and releases the contents of all
RAM files (`retire_ram_contents`) before checking the shared file ledger.

Shared-file reads check all frames in the published interval before
copying. While a sizing owner builds the extension, readers may still
use the old extent. An overwrite of published bytes runs under the
shared-file lock or sets `writing` while outside it. Readers in `settled`
wait for that flag to clear. Writers wait for `sizing`. A one-page overwrite
of a named file can use a plain copy when the page has a single reference,
no pins and the file has no aliases or mappings.

A writable mapping can still race a file operation. Aligned, complete
native words in the shared view use relaxed atomic accesses. Short edges
use atomic bytes. Each word stays within one frame and the requested
interval, so a store never reads and rewrites adjacent mapped bytes.
The lock publishes file state. Sampling a word together is compatible
with the byte view, which promises no snapshot across a racing mapping.
Shared mapped cache pages use the same access rules.

Standalone VFS users keep the 48 buffers for writable regular files.

## Directory watches

Linux [inotify](inotify.md) watches inodes and directory entries. The
VFS carries the resolved parent and basename into an open description.
Providers stage successful namespace changes in commit order and publish
outside their locks. A watch holds no node or mount reference.

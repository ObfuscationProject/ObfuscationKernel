# File System

`ok::fs::VirtualFileSystem` provides a bounded mount namespace over the runtime
`Node` interface. Its initial RAM tree contains `/dev` and `/tmp`; an OS boot
extension can mount a device-backed root before native `/init` starts. The
kernel owns filesystem mechanisms, while ObfuscationOS owns external block
drivers, disk-image creation and root-selection policy.

## VFS and file semantics

The mount table holds eight roots. Lookup normalizes `.` and `..` before
selecting the longest matching mount path, so `/mount/../tmp` resolves through
the parent namespace. Lookup, creation, directory listing, removal, metadata,
read/write, truncate, rename, hard links and sync delegate to the selected filesystem's nodes.
Mounted nodes are not cast to `RamNode`. Unmount and user-facing mount syscalls
are not implemented.

The kernel `DeviceFileSystem`, which ObfuscationOS mounts at `/dev`, provides
`null`, `zero` and `full` and the terminal nodes `tty`, `console`, `ptmx` and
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

`FileSystemMode` records the configured stack rather than performing a mount:

- `ram_only`: the initial built-in VFS tree.
- `ext4_read_only`: the existing read-only ext4 profile label.
- `ext4_read_write`: the OS-selected non-journalled ext4 root.
- `ext4_journaled`: reserved; journal replay is not implemented.

Metadata carries Unix type/permission bits, uid/gid, link count, block size and
allocated block count. The POSIX service checks effective uid/gid permissions;
create and removal require write/execute access on the parent directory. `/tmp`
is initialized as `01777`. RAM file buffers are separate from node metadata:
the RAM filesystems of a VFS share 512 nodes (`max_ram_nodes`) and 48 writable
payload buffers of 4096 bytes, with at most 64 children per directory. A
directory entry is a list record embedded in its node. Only a further hard
link takes one of 64 pooled records. The boot mount at /dev/shm uses separate
storage for regular files.
Exhaustion of any of these is ENOSPC, as on tmpfs, and `statfs` (`df -i /tmp`)
reports the free nodes and buffers. The boot archive may take at most
`max_ram_nodes - ram_runtime_reserve` (256) nodes and is refused at boot
beyond that, so that userland keeps room for sockets and runtime directories.
Until ABI97 the tree had 128 nodes of 3320 bytes: the OS compositor fixture's
105 archive entries and the boot-time nodes filled it exactly, and `mkdir`
failed with ENOMEM. RAM, SimpleFS, boot-archive and FAT names
are limited to 31 bytes (`max_path_segment`); a longer valid component is
ENAMETOOLONG there, for lookups as for creations.

## Names, directory pages and sockets

Pathname components and directory entries hold up to 255 bytes
(`max_name_length`, Linux `NAME_MAX`); each filesystem refuses names beyond
its own limit with ENAMETOOLONG, and ext4 stores the full 255 bytes (lookup,
create, rename, link, unlink, readdir, htree and the durable writer's
directory entries; statfs reports `name_max` 255). Before
`fix/ext4-names-and-sockets` the single constant `max_path_segment = 32`
(`include/ok/fs/vfs.hpp`) capped every component at 31 bytes in the VFS
parser and the ext4 provider.

`DirectoryListing` is one page of `directory_listing_capacity` (32) entries
of 255-byte names, 12.6 KiB, near the old 64-entry, 31-byte page (10.5 KiB),
because getdents and the providers keep a page on the 64 KiB kernel entry
stacks. Larger directories are read in pages through `Node::list_from`
(getdents does); RAM, FAT and ext4 directories page, devfs and sysfs
directories fit one page (static assertions), and `Node::list()` of a larger
directory fails with overflow. `VirtualFileSystem::list(path)` returns the
first page: the rescue shell, the rescue file manager and the OS system GUI
show at most 32 entries of a directory.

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
attempt excludes all RAM and ext4 name changes. The mounted metadata
provider still requires a free destination for a cross-directory move
and returns EEXIST if the checked destination exists.

For checked callers, ext4 also verifies parent write and search permission
at commit for creation, hard links and removal where supported. Unlink and
rmdir check sticky ownership against the victim found at commit. Providers
without checked creation or removal hooks retain the VFS prechecks.

AF_UNIX pathname sockets bind in the RAM namespace and, with the durable
ext4 writer, on ext4: `bind` creates a socket inode (mode `S_IFSOCK`, directory
entry type 6, no blocks, no extent tree and no flags, as Linux and e2fsck
expect of a special inode), the binding retains the ext4 node (stable while
retained, so `connect` finds the listener by identity), and the binding's
release releases it like any retained path, outside the scheduler's
`ofd_table` lock. `unlink` removes the inode like a blockless file. The
read-only and non-durable ext4 profiles and the mounted-metadata lane refuse
socket creation (EOPNOTSUPP); the mounted-metadata lane also keeps its own
31-byte namespace planner limit (`include/ok/fs/ext4/dir.hpp`).

Overwrites preserve bytes beyond the written range, zero-length writes preserve
file size, reads beyond EOF return zero, and extension fills holes with zeros.
`O_TRUNC` and whole-file replacement explicitly truncate. Native `readv`/`writev`
use checked user buffers; `pread`/`pwrite` preserve the shared open-file offset.
`fsync` and `fdatasync` reach the node's synchronization operation. RAM nodes
have no persistent backing; ext4 issues device FLUSH.

## Page cache skeleton

`fs::FilePageCache` (`ok/fs/page_cache.hpp`) holds the page-sized contents of
one file and is owned by its VFS node; `Node::page_cache()` exposes it and
returns null for providers that keep uncached `read`/`write`. No provider binds
one yet: it is the base for shared file mappings and storage write-back, and it
never performs backing-store I/O itself.

Pages are frames of kind `page_cache` from the kernel allocator, charged to the
cache's page account; the sorted page index grows through the kernel slab and
is charged to the cache in bytes. Per-page state is the frame's descriptor:
uptodate and dirty flags and a pin count for mappings and in-flight I/O.
`obtain()` returns an existing page or a new zeroed one that is not uptodate;
only an uptodate page can become dirty; `next_dirty()` walks dirty pages in file
order for write-back, which then marks them clean. `evict_clean()` releases
unpinned clean pages, `truncate()` drops pages past a new end and refuses while
one of them is pinned, and `clear()` (node retirement) refuses while any page is
pinned or dirty. Calls are serialized like the allocators underneath. The hosted
suite is `scripts/test_page_cache.py`; the debug test point
`memory/discovered-ram-frames-and-objects` also drives a cache over real guest
RAM on every profile.

## Device-backed ext4

`ok::fs::Ext4FileSystem` mounts clean supported ext4 volumes through
`ok::driver::BlockDevice`. It supports extent-backed regular files and linear
directories, create/read/write/truncate/unlink, rename/link, mkdir/rmdir, chmod/chown,
directory enumeration and synchronization. Unlinked open inodes remain alive
until the last open-file description closes.

The initial writer accepts 1/2/4 KiB blocks, 128/256-byte inodes and at most
32 block groups. Extent reads support trees up to depth three; mutations require
inline extents with at most four physical runs. Journals, metadata checksums,
64-bit group descriptors, indexed directories and symlink traversal are unsupported. Mount rejects unsupported features before
writes. See [Device-backed ext4](ext4-storage.md) for the complete format and
capacity limits.

Before mutation, ext4 marks the superblock unclean and flushes it. Successful
synchronization marks it clean only when no unlinked open inode remains.
Interrupted mutation requires offline `e2fsck` before a writable mount; the
implementation does not provide journal recovery or crash-atomic updates.

ObfuscationOS supplies real Virtio disk transports for i386, x86_64, arm32,
aarch64, rv32, rv64, loongarch64, mips, mips64 and ppc. Device and reboot-persistence
acceptance use actual QEMU guest I/O, with separate hosted filesystem tests;
physical hardware and hardware SMP storage have not been validated.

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

When the native runtime mounts /dev/shm, each new regular file in its tree
gets a shared-memory file from the native memfd store. The runtime binds
the page pool and registers the store with the scheduler before mounting.
The boot entropy hook can create and size files on the mounted tree.
The RAM inode supplies the name, owner, mode, fixed timestamps and link
count. Directory listing,
exclusive creation, sticky-directory checks, hard links and rename use the
usual RAM paths. All opens share the same contents and size. Truncation,
positioned I/O and append operate on the backing file. F_GET_SEALS returns
F_SEAL_SEAL (1), as on Linux tmpfs. Further seals are refused.

An empty file uses no payload frames. Growth allocates a zeroed frame per
additional page and clears newly exposed bytes in the old partial page,
even if a mapping wrote past EOF. A positioned write beyond EOF leaves a
zero-filled gap. A zero-length append leaves the description offset unchanged.
The allocated count in stat uses 512-byte units. Statfs
reports a mount budget of half the managed native frames in 4096-byte
blocks, with the existing RAM node limits. Unlink or rename over the last
name preserves the data and its charge through the last open reference and
[mapping](memory.md#linux-file-mappings). A pinned frame still counts
against the mount until the pool frees it. Recreating the name creates a
different file. Shutdown detaches the mount before checking the shared
file ledger.

Standalone VFS users that mount without the native store keep the buffer
implementation, including its limit of 16 of the 48 RAM buffers. Other RAM
mounts and non-regular nodes keep their existing storage.

# ext4 255-byte names and AF_UNIX socket inodes (`fix/ext4-names-and-sockets`)

Design: docs/modules/filesystem.md, "Names, directory pages and sockets".
Receipts: ObfuscationEvidence
`receipts/ObfuscationKernel@373c240/fix/ext4-names-and-sockets/`.

## Root cause of the 31-byte limit

One constant, `include/ok/fs/vfs.hpp:31` at 92d4885:
`inline constexpr usize max_path_segment = 32;`. It set:

- the VFS component check (`src/fs/vfs.cpp:180`);
- the path parser (`src/fs/vfs.cpp:2063`, `:2085`);
- the leaf of `parent_for` (`:2328`);
- `DirectoryEntry::name` (`vfs.hpp:154`, `:538`);
- ext4's `valid_name` (`src/fs/ext4_fs.cpp:48`);
- statfs `name_max` (`:294`) and `child_name` (`:2757`);
- the Linux getdents record capacity (`include/ok/abi/linux_directory.hpp:20`).

Sockets failed on ext4 for a separate reason.
`VirtualFileSystem::create_unlocked` (`src/fs/vfs.cpp:1455`) refused every
socket outside the RAM namespace.

## Change

- Components and directory entries hold 255 bytes (`max_name_length`;
  `FixedString<name_capacity>`).
- Each provider refuses names beyond its own limit with ENAMETOOLONG. The
  RAM tree keeps 31 bytes, for lookups and creations. The mounted-metadata
  lane keeps its planner's 31 bytes (`include/ok/fs/ext4/dir.hpp`).
- A directory listing is one 32-entry page (12.6 KiB, so it still fits the
  64 KiB entry stacks). RAM, FAT and ext4 page through `list_from`, which
  getdents uses.
- The durable ext4 writer creates socket inodes: S_IFSOCK, dirent type 6,
  no blocks, no extents. They are retained by the binding and released
  outside the scheduler lock.

The exported headers change (`vfs.hpp`, `linux_directory.hpp`,
`ext4/layout.hpp`, `fat_fs.hpp`). Validated at module ABI 88, the branch
takes module ABI 92, restacked over platform-power's 91
(docs/modules/modules.md). UAPI is unchanged
at 0.17.0, and Linux userland sees NAME_MAX 255 as on Linux.

## Results

| Lane | Head | Result |
| --- | --- | --- |
| build-and-test, ten profiles: configure, okernel, `xmake test`, native-probe, kernel-sdk, eager-copy image | 373c240 | 80/80 steps. mips64 `xmake test` passed on rerun after a host QEMU SIGSEGV (dmesg). An earlier full pass at b0838de: 80/80 |
| `scripts/test_ext4_names_sockets.py` (model + e2fsck/debugfs): csum-htree and modern, 1024 and 4096 | 373c240 | 13/13 PASS: 255-byte names, ENAMETOOLONG at 256, paged getdents, AF_UNIX bind/connect on ext4 socket inodes, e2fsck -fn clean, debugfs sees the socket inodes and names |
| `scripts/test_ext4_linux_roundtrip.py` (Debian 6.1 in QEMU): seven image profiles, durable writer then Linux then durable, two dirty-journal kills each | 373c240 | PASS, first try at this head. Linux writes 255-byte names, sockets and a 230-byte name under a 220-byte directory; the durable writer reads them back; e2fsck -fn clean at every step |
| SDK contract tests (clean archives) | 373c240 | 13/13 |
| hosted suite, eight shards (self and fixture runners, `--ext4-fixture`) | shards 1-2 at 373c240; 3-8 in the live worktree as b0838de..373c240 landed | 174 runners passed, 0 failed; 72 not run (inputs, quarantine, toolchain) |
| `check_runtime_split` / `check_ext4_layout` | 373c240 | runtime.cpp 671 lines (limit 671) / 8 modules, 20 partials, ok |

The first pass of shards 1-2 at b0838de failed four runners:

- `checked_vfs` and `linux_openat`: fixed in 100e770 and dc51277.
- `block_cache`: a host SIGSEGV at 0 s; it passed alone.
- `ext4_durable`: timed out at 3600 s on the loaded host.

Both shards then passed at 373c240 with a 7200 s timeout, `ext4_durable`
included.

Fixes found by these lanes:

- **aa42e4b:** the round-trip init's nested name buffer (gcc
  `-Wformat-truncation`).
- **100e770:** the checked-VFS model pages through a 64-entry RAM
  directory instead of expecting one page.
- **dc51277:** a RAM lookup of a name longer than 31 bytes is ENAMETOOLONG,
  not ENOENT (`test_linux_openat`).
- **373c240:** the round-trip guest waits one second for its console
  before power-off. Two tries lost `OK_LINUX_EXIT` after the longer trees
  on a host at load 37.

## Open

- The rescue shell, rescue file manager and kernel GUI list at most 32
  entries per directory (`VirtualFileSystem::list` returns the first page).
- seat0's input queue holds 64 records and drops the oldest
  (`include/ok/display/seat.hpp:29`). Key bursts lose events there (OS
  `fix/virtio-input-queue`, docs/qualification/VIRTIO_INPUT_QUEUE.md). This
  is not part of this branch.
- No userland read of the kernel log (`/dev/kmsg` or `syslog(2)`). The OS
  log viewer reports it unavailable.

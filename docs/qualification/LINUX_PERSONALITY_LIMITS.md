# Linux personality limits for the musl/BusyBox gate

Slice of `feat/linux-personality` (Kernel issue #6, paired ObfuscationOS
`feat/linux-personality`). The WT1.5 BusyBox gate ran into kernel limits that
ObfuscationOS worked around with patches, held-back applets and a size-checked
recipe ([MUSL_USERLAND](../../../ObfuscationOS/docs/qualification/MUSL_USERLAND.md)).

## Changes

| Limit | Now |
| --- | --- |
| `execve` copied at most 16 argv and 16 envp strings under 256 bytes | `Arguments` keeps up to 64 strings per vector and about 3 KiB of text inline, so an ordinary exec takes no pool pages; larger sets move to one kernel object run that doubles as it fills. Each string with its NUL is at most 128 KiB (`MAX_ARG_STRLEN`), all at most 256 KiB, 2048 per vector; `E2BIG` beyond. Up to 16 KiB of strings and pointer vectors share the 64 KiB initial stack; beyond that the stack grows by their size; the pointer vectors and auxiliary vector form one 16-byte-aligned record |
| A non-ELF file returned `EINVAL`; no `#!` | A file without the ELF magic returns `ENOEXEC`. A file whose first line is `#!interpreter [argument]` runs as `interpreter [argument] path argv[1..]`, through at most four interpreters (`ELOOP` beyond), as Linux `binfmt_script` does; the script needs an execute bit and execute access |
| No `/dev/null`, `/dev/zero` | `fs::DeviceFileSystem` (`include/ok/fs/devfs.hpp`): `null`, `zero` and `full` character devices, constant-initialized, with `kernel_fixed` epoch timestamps that Linux `stat` admits; ObfuscationOS mounts it on `/dev`. Since WT2.2 it also carries `/dev/tty`, `/dev/console`, `/dev/ptmx` and `/dev/pts`, and Linux `stat` reports each device node's `st_rdev` ([terminal contract](../modules/tty.md)) |
| `CLONE_VM\|CLONE_VFORK` returned `ENOSYS` | `vfork` and `clone(CLONE_VFORK \| CLONE_VM)` with the child exit signal borrow the parent space and suspend the group until exec or exit when the freeze succeeds. A running sibling can lead to a [separate child address space](../modules/process-resources.md). On freeze timeout a copy deferred for shared pages can still proceed. A previous memory shortage leads to EAGAIN. Without CLONE_VM the accepted clone form retains ordinary fork semantics. A supplied child stack is installed before publication. |
| `uname`, `sysinfo`, `link`, `symlink`, `fchownat` not routed | The generated Linux ABI tables gain `uname`, `sysinfo`, `link`, `linkat`, `symlink`, `symlinkat`, `chown`, `lchown`, `fchown`, `fchownat` and their 32-bit-ID variants, `vfork`, `statfs`, `statfs64`, `fstatfs`, `fstatfs64`, `utimensat`, `utimensat_time64`, `mknod` and `mknodat` on all ten profiles. The adapter encodes Linux `utsname` (`Linux`, release `6.13.0-obfuscation`, the profile's machine) and `sysinfo` (discovered frames), forwards links and symlinks to the native calls and maps `chown` IDs (`-1` keeps the current one; profiles with `chown32` keep 16-bit legacy calls) onto `change_owner`. The non-journalled ext4 writer gains `change_owner` (root only; set-ID bits cleared as Linux does) |
| `utimensat` not routed | `fs::TimestampChange` and `Node::set_times`; the non-journalled ext4 writer sets them on maintained mounts. `PosixService::utimensat` follows Linux permission rules; the adapter decodes time32 and time64 records, `UTIME_NOW`, `UTIME_OMIT` and a NULL path |
| `statfs` not routed | `Node::filesystem_statistics`; the non-journalled ext4 writer reports its superblock counters. The adapter encodes `statfs` and `fstatfs`, including legacy word-sized records and the sized 64-bit-counter forms on ILP32, in each architecture's layout, including the mips orderings and arm's packed record |
| A directory listing held 64 entries; `getdents` of a larger directory failed with `EOVERFLOW` | `Node::list_from` returns the listing that starts at a stream position; both ext4 providers resume their scan there and the POSIX directory stream fetches pages as it advances |
| ppc admission read at most 512 KiB, MIPS ABI flags at most 128 KiB | When an admission reports a prefix shortage the loader reads the requested prefix, up to 16 MiB, into a kernel object run |

`StatusCode` gains `exec_format` (`ENOEXEC`) and `argument_list_too_long`
(`E2BIG`); `TimestampSource` gains `kernel_fixed`; `Node` gains `list_from`,
`set_times` and `filesystem_statistics`. These change exported headers and the
`Node` vtable, so under PLAN rule 2 the merge needs a module ABI bump that the
paired ObfuscationOS branch consumes.

## Still open

- **Path component length.** `max_path_segment` stays 32 (31-byte names).
  `DirectoryEntry` names, the journalled writer's 16 retained names per node
  and SimpleFS's on-disk name capacity are sized by it, and listings are
  returned on the kernel stack; 255-byte names need those decoupled first.
- **FIFOs.** `mknod`/`mknodat` remain unrouted: named pipes need FIFO nodes in
  the VFS and the providers. `mkfifo` and `mknod` stay held back.
- **`/proc`.** Processes, CPU time and memory are there since
  docs/modules/procfs.md, enough for `ps`, `top`, `free` and `pidof`. `df`
  still needs a mount table (`/proc/mounts` or `/etc/mtab`) as well as
  `statfs`. Descriptor links are available under `/proc/PID/fd`.
- **Journalled root.** The journalled ext4 writer still refuses hard links,
  symbolic links, `set_times` and `filesystem_statistics`; the guest's default
  root uses the non-journalled writer.

## Descriptor validation

An invalid descriptor gives EBADF before output copy on fstatfs and
fstatfs64 with the correct record size. The libc fpathconf function has
no Linux syscall number. A libc that returns a constant without querying
the descriptor must validate it in user space.

## Tests

Hosted (`scope=model`): `scripts/test_native_exec_arguments.py` (inline sets, arena growth,
prepend/replace, `MAX_ARG_STRLEN`, `ARG_MAX` and per-vector bounds, nested
`#!` interpreters and the four-level limit, execute-bit refusal, `ENOEXEC`),
plus the existing runtime suites on the integration tree.

QEMU guest (`scope=hardware`): `tests/userland/sh-acceptance.sh` gains
`exec_args`, `exec_env`, `exec_script`, `exec_enoexec`, `dev_null`,
`dev_zero`, `dev_full`, `uname`, `uptime`, `hostname`, `links`, `chown`,
`touch`, `statfs`, `listing`, `listing_glob`, `bc` and `bzip2`. Results per
profile are in the paired ObfuscationOS note.

## Receipts

Validated at module ABI 77 on `feat/linux-personality` `6968183`, which merges the
four P1 review branches, with ObfuscationOS `feat/linux-personality` (guest runs at
`8cb051a`, tip `9d9bae5`): ObfuscationEvidence `receipts/ObfuscationKernel@6968183/feat/linux-personality/{kernel-ten-profile,hosted-runners,sdk-contracts,os-consumer}` and `receipts/ObfuscationOS@9d9bae5/feat/linux-personality/{port-builds,userland-gate}`.

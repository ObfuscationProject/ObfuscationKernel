# POSIX Interface

The syscall namespace uses POSIX/Linux-compatible numbers for common calls such
as `read`, `write`, `open`, `close`, `getpid`, `fork`, `execve`, and `exit`.

The current kernel exposes a bounded POSIX service over RAM and mounted filesystems. It is not a
complete POSIX implementation yet, but it provides enough real file-descriptor,
time, identity, and memory-mapping behavior for kernel debug tests, early
user-mode ABI work, and glibc startup probes.

Downstream code should treat `include/ok/uapi/syscall.h` as the public 0.1.x
UAPI. Kernel C++ headers under `include/ok/syscall`, `include/ok/posix`, and
`include/ok/fs` remain implementation headers unless this document says
otherwise.

## Removable media limits

An OS mount may expose FAT32, exFAT or read-only ISO 9660 (including
Rock Ridge and Joliet). One uid, gid and mask apply per mount. Defaults give
root-owned 0644 files and 0755 directories before read-only restrictions.
FAT creation requires the resulting owner and mode. FAT supports rename,
replacement, unlink, open unlinked files and truncation. It has no hard
links, symlinks, per-file chmod or chown. ISO symlinks come from Rock Ridge.
Shared file mappings are unavailable on these mounts.

* Names must fit 255 bytes after UTF-8 encoding. FAT uses at most 255 UTF-16
  units, rejects trailing dots and spaces and shares long names with 8.3
  aliases. exFAT uses the medium's case mapping. ISO lookup preserves case.
* FAT32 files have a 4294967295-byte limit. exFAT file lengths and ISO
  multi-extent reads support 64-bit addressing through the kernel node
  operations. The native-width descriptor and syscall paths still have their
  existing offset limits on ILP32. A native-width metadata size saturates at
  SIZE_MAX. Kernel callers use `size64()` for the exact length.
* FAT mounts admit 128 node identities, 8192 cluster runs and 65536 slots
  per directory. ISO admits 256 identities and 1024 extents per volume.
  Unsupported layouts or capacity exhaustion can fail mount.
* FAT timestamps cover 1980 through 2107. FAT32 stores access dates and
  two-second modification times. exFAT stores two-second access times,
  10 ms modification times and signed quarter-hour UTC offsets. Unknown
  offsets use the configured mount offset, UTC by default. Creation time
  does not populate POSIX change time.
* Ordinary sync flushes FAT media. A retained unlinked allocation keeps
  sync busy. Interrupted exFAT changes can leave a dirty, read-only volume,
  lost names or allocated but unreachable space. Check it before writing
  again. A multi-sector write or rename has no crash-atomic guarantee.
  [Ordering and limits](fs/FAT_MOUNTED_PROFILE.md) describe the cut model.

## Trusted-buffer kernel/model calls

- `getpid`
- `read`
- `write`
- `open`
- `openat`
- `creat`
- `close`
- `close_range`
- `dup`, `dup2`, `dup3`
- `stat`
- `lstat`
- `fstat`
- `newfstatat`
- `lseek`
- `pread64`
- `pwrite64`
- `fsync`, `fdatasync`
- `truncate`, `ftruncate`
- `readv`
- `writev`
- `mkdir`
- `mkdirat`
- `unlink`
- `unlinkat`
- `rmdir`
- `rename`, `renameat`, `renameat2` with `RENAME_NOREPLACE`
- `link`, `linkat`
- `chdir`
- `fchdir`
- `getcwd`
- `access`
- `faccessat`
- `faccessat2`
- `fcntl`
- `getdents64`
- `uname`
- `clock_gettime`
- `clock_getres`
- `nanosleep`
- `clock_nanosleep`
- `gettimeofday`
- `time`
- `getppid`
- `gettid`
- `getuid`, `geteuid`, `getgid`, `getegid`
- `getrlimit`
- `prlimit64`
- `sysinfo`
- `brk`
- `mmap`
- `mprotect`
- `munmap`
- `arch_prctl`
- `futex`
- `getrandom`
- `set_tid_address`
- `set_robust_list`
- `rseq`
- `rt_sigaction`
- `rt_sigprocmask`
- `sched_yield`
- `exit`
- `exit_group`
- `umask`
- `ok_debug` and `load_module` (kernel table only)

The UAPI reserves numbers 1024 and 1025 for these two handlers. Native
user calls return `-ENOSYS` (-38) even for effective UID 0. The dispatcher
does not read a user path or call either handler.

The native runtime adds real `fork`, `execve`, `wait4` and `pipe` over the
canonical process table, with guarded user copies. Its supported subset is
narrower than this internal table: model `mmap`, signal or futex behavior is not
exposed as native implementation. See [Native execution](NATIVE_EXECUTION.md)
for the exact scope, tests and limits. Native `poll` accepts
[child event descriptors](modules/process-resources.md#native-child-events)
alongside other descriptors.

`stdin`, `stdout`, and `stderr` are reserved as descriptors `0`, `1`, and `2`.
File descriptors and memory mappings are fixed-capacity kernel objects, not
hosted runtime handles. Path operations resolve absolute paths, working-directory
relative paths, and `openat`-style directory-relative paths against the mounted VFS namespace.
Identity calls are backed by the kernel user manager, and VFS permission checks
use the effective uid/gid carried by the active POSIX credentials. File opens
check read/write bits, directory listing checks read permission, and create or
remove operations require write and execute permission on the parent directory.
Process, signal, futex, and rseq calls currently use single-process fallback
semantics unless a richer subsystem exists behind them.

## Linux personality

| Area | Linux interface and limits |
| --- | --- |
| Mapping | [mmap and mmap2](modules/memory.md#linux-file-mappings) accept STACK, DENYWRITE, EXECUTABLE, NONBLOCK, FIXED_NOREPLACE and LOCKED. GROWSDOWN gives EINVAL. |
| Locking | [mlock, mlock2, munlock, mlockall, munlockall](modules/memory.md#memory-locking) account against RLIMIT_MEMLOCK. |
| Clocks | [clock_gettime, clock_getres and clock_nanosleep](modules/syscalls.md) include BOOTTIME, TAI and named CPU clocks. RAW and COARSE support queries only. |
| Descriptors | [devfs](modules/tty.md) links /dev/stdin, /dev/stdout and /dev/stderr through /proc/self/fd. |
| Scheduling | [Policy, parameters, priority ranges, attributes and RR interval](modules/syscalls.md) cover time sharing. FIFO and RR cannot be installed. |
| Signals | [rt_sigqueueinfo and rt_tgsigqueueinfo](modules/syscalls.md) check the supplied code against the calling TID. A caught signal pending on continue interrupts ppoll. |
| PTYs | [TCXONC and TIOCSPGRP](modules/tty.md) control flow and foreground selection. |

## Compatibility Goals

- POSIX process model: fork, exec, wait, signals, process groups, sessions.
- POSIX file model: file descriptors, directories, permissions, mounts, pipes.
- POSIX memory model: `mmap`, `mprotect`, `brk`, copy-on-write, user/kernel
  protection.
- POSIX time model: monotonic and realtime clocks, timers, sleeps.
- POSIX IPC: pipes, signals, shared memory, and message queues.
- POSIX device model: `ioctl`, TTY, block devices, network sockets.

## Current Contract

New syscall handlers should return `ok::syscall::Response`, must preserve
negative error semantics at the user boundary, and should map internal
`ok::StatusCode` values to stable POSIX `errno` values consumed by the OS libc
shim. The POSIX service itself should remain freestanding and should
use fixed-capacity kernel containers.

## File semantics and native ABI

Overwriting byte zero preserves the remaining file, zero-length writes leave size
unchanged, reads beyond EOF return zero, and truncate extension returns zero-filled
bytes. Positioned I/O preserves the shared open-file offset and `pwrite` uses its
explicit position even with `O_APPEND`. Native vectored calls validate the whole
iovec array and copy through one bounded kernel buffer. Ext4 retains unlinked open
inodes until the last open-file description closes. `fsync`/`fdatasync` reach the
real device FLUSH operation; RAM nodes synchronize trivially.

The common syscall numbering is project UAPI, not each platform's Linux ABI.
ELF32 profiles use 32-bit pointers and native `off_t`; `int64_t` and `uint64_t`
remain 64-bit on every profile. See the OS libc shim for exported POSIX wrappers.
`getdents64` uses fixed 64-bit inode/offset fields and native byte order, including
on 32-bit and big-endian targets. Directory reads retain their opened node when
the mount namespace changes; mounted directories cannot be removed with `rmdir`.

`getdents64` records keep 64-bit inode/offset fields on both ILP32 and LP64;
integer fields use the native process byte order, and the record-length/name
offsets are 16/19 bytes. Directory descriptors retain the opened node across
mount changes. Mounted directories cannot be removed while mounted.

The positioned-I/O and synchronization entry points distinguish bad descriptors
(`EBADF`), nonseekable streams (`ESPIPE` for positioned I/O), and unsupported
synchronization targets (`EINVAL`). These cases are checked by the userland
acceptance program and the host process-resource model tests.

## Status of descriptors without a file

`fstat` and `statx` answer for them as Linux does. A socket of any family has
the type `S_IFSOCK`, mode 0777 and an inode number no other open socket has;
`dup` and `fork` keep it. An epoll instance, an eventfd, a timerfd and a
signalfd have no type bits, mode 0600 and one inode number for all. All belong
to user 0, because the kernel does not keep who made them, and have no times:
`statx` leaves these out of its mask.

## Linux POSIX queues

[Named message queues](modules/mqueue.md) share open descriptions and
use the Linux mq_* syscalls. Their read-only limits appear under
`/proc/sys/fs/mqueue`.

## Linux file and descriptor flags

`close_range` uses inclusive unsigned endpoints and ignores holes. A reversed
range or unknown flag is `EINVAL`. `CLOSE_RANGE_CLOEXEC` marks the entries.
`CLOSE_RANGE_UNSHARE` works with a private table. A live sibling makes it
`EOPNOTSUPP` because this kernel has one descriptor table per process.

`renameat2` supports zero and `RENAME_NOREPLACE`. Exchange, whiteout and
invalid combinations return `EINVAL` without changing the namespace.
`faccessat2` accepts the three access bits, `AT_EACCESS`, `AT_EMPTY_PATH`
and `AT_SYMLINK_NOFOLLOW`. Unknown bits give `EINVAL`.

`memfd_create` accepts names up to 249 bytes, `MFD_CLOEXEC` and
`MFD_ALLOW_SEALING`. The kernel returns `EINVAL` for `MFD_NOEXEC_SEAL`
or `MFD_EXEC` so callers can retry without them. Unknown bits and huge
page sizes without `MFD_HUGETLB` also give `EINVAL`. A valid huge page
request returns `EOPNOTSUPP`.

## Names of threads

`prctl` knows `PR_SET_NAME`, `PR_GET_NAME`, `PR_GET_TID_ADDRESS` and
`PR_SET_NO_NEW_PRIVS` / `PR_GET_NO_NEW_PRIVS`. The latter pair requires
zero in unused arguments. The flag is per thread, can only be set to 1,
is inherited at creation and survives exec. This kernel does not grant
set-ID or file capabilities on exec. Other options return `EINVAL`.
A name has at most 15 bytes, a longer one is cut. The leader's name is the one
procfs shows for the process and `execve` sets. A new thread and a forked child
start with their creator's name.

## Process and system monitoring

The native and Linux ABIs read the same [procfs tree](modules/procfs.md).
Use decimal PID and TID names, `self` for the caller and `task/TID` for
individual live threads. Read until EOF even when stat reports zero size.
Use the final closing parenthesis to find the state in `PID/stat`. Times
are in ticks of 1/100 second, `statm` uses pages and memory lines marked
`kB` use 1024 bytes. The seven `PID/io` counters distinguish syscall traffic
from the storage work visible to this kernel.

Process listings, status, stat, statm, comm and cmdline are public.
Reading io, smaps, smaps_rollup, cwd, exe, root, fd or fdinfo requires access
to the target. Descriptor entries use decimal numbers. Read links with
readlink and parse fdinfo flags as octal Linux flags for the target ABI,
including the descriptor's close-on-exec bit. Socket and pipe identifiers
match fstat. No path, socket row or wait-channel field exposes a kernel
pointer. A descriptor retained across image replacement, exit or descriptor
reuse can fail. Discard the sample and reopen by name.

For system totals use stat, meminfo, vmstat, loadavg and uptime. The
interrupt, network and mount tables expose the available kernel records.
The uname fields below `sys/kernel` are read-only. Applications must
tolerate missing files and fields, including disk and partition tables,
softirqs and proportional memory accounting. See the
[coverage notes](modules/procfs.md#coverage-and-limits) for units,
unsupported metrics and the scope of counters.

## Linux positioned vectors

Vectored calls take up to 1024 iovecs, as Linux does. The whole list is
checked. `readv`, `writev`, `preadv`, `pwritev` and their v2 forms move the
first 16 vectors that are not empty, TCP calls the first 64. A longer list
therefore ends with a short count on pipes, stream sockets, terminals and
files. Loop on the count, as for any short transfer. On a pipe such a list
is not whole even within PIPE_BUF, and a short `readv` does not mean that the
pipe is empty. UNIX and UDP messages
move the whole list, as `readv` and `writev` on UDP sockets do. Vectored
calls on UNIX datagram sockets, console input and event descriptors still
refuse more than 16 vectors with `EINVAL`.

`preadv`, `pwritev`, `preadv2` and `pwritev2` share these limits.
On 32-bit profiles the two offset words are low first, including on MIPS
and PPC. On 64-bit profiles the first word holds the offset. The v2 flags
are in argument six. An offset of -1 in v2 uses and advances the shared
position. Explicit offsets leave it unchanged and require a seekable file.

Writes honor `O_APPEND`. `RWF_APPEND` and `RWF_NOAPPEND` override it for one
request and conflict with each other (`EINVAL`). `RWF_DSYNC` and `RWF_SYNC`
use the file's sync operation after writing. `RWF_HIPRI` is a hint. Other bits,
including `RWF_NOWAIT` and `RWF_ATOMIC`, return `EOPNOTSUPP`.

## File copies

`sendfile` and `sendfile64` copy between regular files across mounts.
`copy_file_range` requires regular files on the same mount. Crossing
mounts returns `EXDEV`, directories give `EISDIR`, stream output or
nonzero flags give `EINVAL`, and an append target gives `EBADF`. A copy is a request like `read` and `write`: it owns both
positions and the target's writer while it waits for a commit or yields. The
position of a descriptor, or the caller's offset in its place, moves by the bytes
that were written. `copy_file_range` refuses overlapping ranges of one file.

Only the sendfile calls also accept a pipe, [named FIFO](abi/linux-pipes.md),
UNIX stream or TCP stream as the output. A stream has no output position.
Supplying one returns `ESPIPE`. The input must be a regular file. A full
nonblocking output returns `EAGAIN` before progress. A blocking copy keeps
both descriptions pinned while waiting for room and releases its position
claims during the wait. A caught signal can interrupt that wait with
`EINTR` or restart it under `SA_RESTART`. After progress, a short write or
backpressure returns the accepted prefix. The next copy starts at the
first byte still owed.

Creating a regular file by a name with a trailing slash returns `EISDIR`; `bind`,
`mknod` and `symlink` return `ENOENT`.

## Namespace operations

`rename`/`renameat` and `link`/`linkat` operate on RAM and writable ext4 mounts.
Both user pathname arguments are copied before mutation. Directory-relative
calls support independent source/destination dirfds and `AT_FDCWD`. A hard link
shares inode contents and link counts; directory hard links are rejected.
Renaming two names of the same inode succeeds without removing either name.
Replacing a file keeps its old open descriptions usable until final close.
Directory rename supports cross-parent moves and empty-directory replacement,
and rejects ancestry cycles. Cross-mount operations return `EXDEV`.
`RENAME_NOREPLACE` gives `EEXIST` for every existing name, including another
name of the same inode and an empty directory. The provider confirms in the
commit itself that the name is still free, so a name created meanwhile on
another CPU is never replaced. Exchange and whiteout are not supported.

Cwd and directory descriptors retain directory objects and their mount identity, so relative operations,
`fchdir` and `getcwd` follow a renamed directory, including after fork. Two mounts
of one filesystem remain distinct for `..` traversal and cross-mount checks. Removed,
replaced or mount-covered directories cannot be reconstructed in the current
namespace: `getcwd` returns `ENOENT`. Relative path operations start at the held
object, including `.` in a removed directory and entries beneath a covered
directory. They never resolve a reused pathname. New entries in detached RAM
directories are rejected. Reconstructed paths and the common
[resolver](PATH_RESOLUTION.md) support 4095 bytes per path, 255 per
component and up to 40 symbolic-link expansions. RAM and supported
[ext4 profiles](modules/ext4-storage.md) provide symlinks, `readlink`
and no-follow operations.

Rename requires write/search access to both parents and honors sticky-directory
ownership. Access checks count the process's supplementary groups: `setgroups`
(root with a single thread) stores up to 32, fork and exec keep them. chmod by a
member of only a supplementary group still loses the setgid bit. Both naming calls check search permission on every traversed directory,
starting at root for absolute paths or the held cwd/dirfd for relative paths. `linkat` accepts
`AT_SYMLINK_FOLLOW`; the empty-path extension is rejected with `EINVAL`. The native acceptance covers these calls
on all profiles, with hosted tests for permissions and failure semantics.

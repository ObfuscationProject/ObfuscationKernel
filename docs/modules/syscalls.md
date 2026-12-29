# System Calls

`ok::syscall::Table` maps syscall numbers to handlers. Function-backed handlers
must satisfy `SyscallCallable`.

The native runtime routes Linux syscall numbers through one 512-byte
reverse table per selected ABI. MIPS subtracts its ABI base, ARM handles
the private TLS number separately and aliases select the first generated
row. Holes retain the locked fallback, including separate socket decoders.
Positioned vector calls remain locked and count in `other`. Identity reads
use the selected thread. Realtime and monotonic reads use the clock record
encoder directly. CPU clocks keep their scheduler accounting path.
The [bounded return](scheduler.md#bounded-return) applies to both
personalities and preserves the forced kernel-lock option.

The x86_64 SYSCALL stub switches to the owned stack, saves the return
PC and flags from RCX and R11 and writes the general registers directly
to the backend frame. It passes the stack capture address to the syscall
trap handler. Exceptions and IRQs keep their vector and error frames.
Both paths resume RCU before kernel service. Re-entry still validates
the user mapping, stack pointer, TLS bases and flags and uses IRETQ.
Direct Linux calls read only the required register words. O32 arguments
beyond the fourth still need the checked stack decoder.

On x86_64 a pinned return borrows the CPU trap record until re-entry.
Small user copies check both leaves before touching either half of a
split value. Mask and monotonic clock transfers have fixed-width helpers.
All retain the translation window and live permission checks.

A sole Linux caller can complete a one-chunk RAM `pread64`, cached
ext4 `pread64` or `pwrite64`, or an ext4 `fsync` or `fdatasync` in
the backend after FP spill. Stop and exec admission still apply. A
synchronous read borrows the installed descriptor. Writes and barriers
pin it and can hand the reference and any writer claim to a checkpoint
continuation. Only the captured frame can register a wait. An older
writer or a checkpoint that refused admission sends the call through
ordinary dispatch before any bytes move.

Scalar positioned calls can transfer directly between a cached ext4
page and mapped user memory. The provider only tries a non-resolving
copy. [File I/O](filesystem.md) describes the fallback and prefix rules.
See the [cached read cost trace](../qualification/READ_COST.md) for
the x86_64 path and the assumptions behind its estimates.

The public downstream header is `include/ok/uapi/syscall.h`. It is C-compatible
and freezes the 0.1.x syscall numbers, errno values, file flags, memory flags,
and simple native ABI structs used by the Linux-style dispatcher. Kernel C++
headers are still implementation details unless a symbol is mirrored through
that UAPI header.

`DispatchMode` records the intended syscall entry profile:

- `trap`: generic architecture trap path.
- `fast_path`: architecture fast syscall instruction path.
- `vdso_assisted`: user-mapped helper page path.

Implemented baseline syscall groups:

- FD I/O: `read`, `write`, `pread64`, `pwrite64`, `readv`, `writev`, `close`,
  `close_range`, `dup`, `dup2`, `dup3`, `fcntl`, `ioctl`.
  Native `close_range` accepts inclusive ordered bounds and zero flags.
  Numbers beyond the descriptor ceiling are ignored after validation.
  Linux also accepts CLOEXEC and private-table UNSHARE. See
  [Linux file and descriptor flags](../POSIX.md#linux-file-and-descriptor-flags).
- Linux socket batches use direct sendmmsg and recvmmsg numbers, including
  recvmmsg_time64 on profiles with that entry. See the [socket and
  interface limits](network.md#linux-interface-enumeration-and-socket-options).
- Paths and metadata: `open`, `openat`, `creat`, `stat`, `lstat`, `fstat`,
  `newfstatat`, `mkdir`, `mkdirat`, `unlink`, `unlinkat`, `chdir`, `fchdir`,
  `getcwd`, `access`, `faccessat`, `faccessat2`, `getdents64`.
- Time and identity: `getpid`, `getppid`, `gettid`, uid/gid queries,
  `clock_gettime`, `clock_getres`, `nanosleep`, `clock_nanosleep`,
  `gettimeofday`, `time`, `uname`, `sysinfo`. Native and Linux `sysinfo`
  read uptime from the live monotonic accounting clock. Without a clock
  sample the POSIX service uses its stored time, as in the hosted model.
- glibc startup support: `brk`, `mmap`, `mprotect`, `munmap`, `arch_prctl`,
  `futex`, `getrandom`, `getrlimit`, `prlimit64`, `set_tid_address`,
  `set_robust_list`, `rseq`, `rt_sigaction`, `rt_sigprocmask`, `sched_yield`,
  `exit`, `exit_group`, `umask`.
- Kernel debug: `ok_debug`.

Native parents can poll [child events](process-resources.md#native-child-events)
alongside other descriptors with `OK_SYS_CHILD_EVENTS` and `OK_SYS_POLL`.
Collection remains with `OK_SYS_WAIT4`.

[Native process jobs](process-jobs.md) add `OK_SYS_JOB_CREATE`,
`OK_SYS_JOB_FORK`, `OK_SYS_JOB_SIGNAL` and `OK_SYS_JOB_QUERY`. System
accounts outside a job can create one. A job fd reports readable while
the job has no live members.

Terminal ioctls, `/dev/ptmx` and `/dev/pts` opens, `OK_O_NOCTTY`, job-control
waits and native SIG_DFL/SIG_IGN dispositions (UAPI 0.17, `ok/uapi/termios.h`
and `ok/uapi/job_control.h`) are described in the [terminal contract](tty.md).

On x86_64, aarch64 and rv64 the native runtime runs the Linux `getpid`,
`gettid`, `clock_gettime` and `clock_getres`, and `read`, `write`, `pread64`,
`pwrite64`, `lseek`, `fsync` and `fdatasync` on ext4 regular files, as kernel
sections without the big kernel lock when admission accepts them; every other
call, and every declined one, runs under the lock. See
[SMP](smp.md#kernel-sections). Long scalar, vectored and positioned file
calls can [resume on a later pick](scheduler.md#file-syscall-continuations).
A locked call keeps its locked dispatch policy on resume.

The number table reserves common POSIX/Linux-compatible syscall IDs to make the
future user ABI predictable. File-oriented syscalls currently route into
`ok::posix::PosixService`, which is backed by the RAM VFS.

`LinuxSyscallAbi` currently implements the x86_64 register convention:
syscall number in `rax`, arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8`, and
`r9`, and the return value in `rax`. `LinuxSyscallDispatcher` maps failed
`Status` values to negative `OK_E*` errno values. Unknown syscalls and reserved
process/IPC syscalls that are not implemented in the current profile return
`-OK_ENOSYS`.

The Linux personality serves [getrusage, times, wait4 usage and CPU
clocks](process-resources.md#cpu-accounting), [pipe controls](../abi/linux-pipes.md),
[UNIX stream names, options and shutdown](../abi/linux-unix-pathname.md)
and [advisory file locks](desktop-abi.md#advisory-file-locks).

# System Calls

## Dispatch

For a user trap start at `run_step` in
[entry.cpp](../../src/user/runtime/entry.cpp). The native personality
uses `hw::syscall`, [native numbers](../../include/ok/uapi/syscall.h)
and `dispatch`. Linux uses `NativeBridge<Profile>` and
[linux_bootstrap.hpp](../../include/ok/user/linux_bootstrap.hpp).
MIPS uses a3 to report errors. PowerPC uses CR0.SO. The other profiles
return negative errors. O32 arguments after the fourth need a stack copy.

[LinuxNumbers](../../include/ok/abi/linux_dispatch.hpp) indexes 512
one-byte operation slots. It subtracts 4000 on mips and 5000 on mips64.
The first generated alias wins. ARM private TLS is separate.
`ClassifiedCall` also indexes 512 larger rows for sockets, desktop
calls and other properties. A hole in the generated operations can
still reach a handler. Examples include clone3 and epoll_pwait2
(base plus 435 and 441), splice and socket batches.

`route_linux` and `route_native` combine the
[lock policy](../../src/user/runtime/dispatch_policy.hpp) with the caller,
descriptor and continuation state. Eligible paths include identities,
clock reads, file and socket I/O, futexes, memory management, signals,
timers and polling. The [locking guide](locking.md#what-still-takes-the-big-kernel-lock)
lists the exceptions. `smp_unlocked=n` forces locked dispatch.

Positioned vector calls remain locked and count in `other`. Identity reads
use the selected thread.

## Linux clocks, scheduling and signals

Realtime and monotonic reads use the clock record
encoder directly. Linux MONOTONIC_RAW, MONOTONIC_COARSE and BOOTTIME
use the monotonic provider. REALTIME_COARSE and TAI use realtime. There
is no suspend interval, clock slew or configured TAI offset. Coarse reads
retain the provider precision.

| Linux clock | gettime and getres | clock_nanosleep |
| --- | --- | --- |
| MONOTONIC_RAW, REALTIME_COARSE, MONOTONIC_COARSE | Provider above | EOPNOTSUPP |
| BOOTTIME | Monotonic | Relative and absolute |
| REALTIME_ALARM, BOOTTIME_ALARM | Realtime and monotonic respectively | EPERM for a valid request without wake-alarm capability |
| TAI | Realtime with zero offset | Relative elapsed time, absolute wall time |
| Process CPU, current or named | Process residency including exited threads | Relative and absolute |
| Thread CPU, current or named | Live thread in the caller's group | Relative and absolute for another thread in the group, EINVAL for self |

Negative CPU clock IDs select PROF (total), VIRT (user) or SCHED
(residency). The first two report a 100 Hz accounting tick and SCHED
reports one nanosecond. An absent target gives EINVAL, including a null
getres destination. The deadline service probes CPU sleeps and absolute TAI
sleeps every one to ten milliseconds. Only a sample of the requested
clock can expire the wait. Signal interruption uses that same sample for
the remainder. Loss of the target gives EINVAL and loss of the wall
provider gives EIO. Absolute CLOCK_REALTIME remains outside this adapter.

| Linux scheduling calls | Result |
| --- | --- |
| sched_getscheduler, sched_getparam, sched_getattr | Current or named thread, 4-byte priority and up to 56 bytes of attributes (buffer size 48 to 4096, flags zero) |
| sched_get_priority_min, sched_get_priority_max | 1–99 for FIFO and RR, zero for OTHER, BATCH, IDLE and DEADLINE |
| sched_rr_get_interval, sched_rr_get_interval_time64 | Returns 10 ms in the target timespec layout |
| sched_setscheduler, sched_setparam, sched_setattr | [Time sharing](scheduler.md#time-fairness) at priority zero. Valid real-time requests give EPERM even to root. A fair slice must be zero or 2 ms. Unsupported flags give EINVAL. |

The [scheduling adapter](../../include/ok/user/linux_scheduling.hpp)
also checks reset-on-fork and permission to raise priority. A zero
sched_setattr size selects 48 bytes. A nonzero size outside 48–56
returns E2BIG after a successful size write. On 32-bit profiles
sched_rr_get_interval_time64 uses base plus 423. rv32 has only this form.

| Linux signal call | Result |
| --- | --- |
| rt_sigqueueinfo | Send to the process queue, using the supplied PID and the syscall signal number |
| rt_tgsigqueueinfo | Send to the named thread, checking both IDs |
| ppoll, ppoll_time64 | A caught signal pending after a [stop and continue](tty.md) interrupts before a readiness rescan |

Queued sends copy a 128-byte record. They carry the sender words, errno,
code and target-width value. The MIPS profiles swap errno and code. A
nonnegative code or SI_TKILL sent to a different task gives EPERM, even
within a thread group. The ordinary credential check still applies.
A caller-supplied timer code cannot acknowledge a kernel timer. A full
real-time queue gives EAGAIN. Standard signals coalesce.

## Linux IPC and sockets

- [System V IPC](sysv-ipc.md) routes `shmget/shmat/shmdt/shmctl`,
  `semget/semop/semtimedop/semctl`, `msgget/msgsnd/msgrcv/msgctl`
  and legacy `ipc` through `sysv_resume` and `sysv_call`.
- [POSIX queues](mqueue.md) use `queue_arguments` and `queue_call`
  in the locked step. The timed operations use absolute wall time.
  System V semaphore timeouts use relative monotonic time.
- [Route netlink](network.md#route-netlink) uses direct Linux socket
  numbers. The locked path checks the descriptor before dispatching a
  transfer. A netlink descriptor can also receive an mq_notify cookie.
  The older socketcall number is 102 on i386 and ppc and 4102 on mips.
  Its selectors have separate coverage.

## Linux futex waits and clocks

WAIT_BITSET and WAKE_BITSET share the ordinary futex buckets, frame
pins, handover and result arbitration. Both accept shared and private
keys. The sixth argument is a nonzero 32-bit mask. A wake counts
waiters whose masks intersect its own. Ordinary operations use all
bits and requeue preserves the waiting mask.

WAIT uses a relative monotonic duration. WAIT_BITSET uses an absolute
monotonic deadline or, with CLOCK_REALTIME, an absolute wall deadline.
Wall waits recheck the clock at bounded scheduler intervals so setting
the clock can move expiry in either direction. The profile syscall
selects the timespec width. A caught signal can restart an untimed
wait with SA_RESTART. A timed wait returns EINTR. A completed wake
or timeout keeps its result across signal delivery.

The user clock ELF exports clock_gettime in the profile's supported
time widths. On any miss, including process and thread CPU clocks, it
issues the corresponding syscall and returns its result. clock_getres
and gettimeofday use syscall paths directly. The latter returns a
target-word timeval and a zero timezone on profiles with that number.
RV32 uses time64 clock calls. The [legacy time call](../../src/user/runtime/linux_time.hpp)
on x86_64, i386, MIPS O32 and PPC32 returns whole realtime seconds. A
non-null pointer receives the same value as one target long. Unrepresentable
time32 values give EOVERFLOW.

## Linux restartable sequences

[Registration](../../src/user/runtime/linux_rseq.hpp) belongs to a thread's
entry stack lease. A private fork copies the caller's registration. Thread
creation, vfork and successful exec start with none. The record needs
32-byte alignment and at least 32 bytes. A duplicate registration gives
EBUSY, a different address or length gives EINVAL and a mismatched signature
gives EPERM. Unregister with flag 1 resets cpu_id to -1.

The scheduler updates the two CPU fields on migration. Node zero is the
only NUMA node and the CPU index supplies a concurrency ID. Before ordinary
signal delivery on a scheduled return the runtime checks the active
version-zero critical section and the signature preceding its abort PC.
It clears the descriptor and redirects an interrupted PC in the half-open
pre-commit interval. Invalid descriptor memory or signature terminates the
process with SIGSEGV. The supported protocol uses zero flags. There is no
membarrier integration or rseq feature advertisement in auxv.

## Other Linux paths

The twelve [extended attribute calls](../../src/user/runtime/linux_xattr.hpp)
check the target and return EOPNOTSUPP (ENOTSUP) on all providers, including
for a list query. They cannot persist attributes, ACLs or security labels.
Path forms follow the last symlink except for the l-prefixed calls. The
descriptor forms reject closed and O_PATH descriptors. The adapter checks
attribute names, set flags and set value ranges before lookup.

The Linux getrandom adapter accepts NONBLOCK, RANDOM and INSECURE.
RANDOM with INSECURE or unknown flags gives EINVAL. All valid requests
use the same trusted source. A missing source returns EAGAIN for a
nonempty read. The native flag contract is unchanged. See the
[Linux program comparison](../qualification/LINUX_PROGRAMS.md).

Linux clone checks incompatible thread, signal, namespace and PIDFD
flags before task admission. Invalid combinations give EINVAL.
Linux clone3 reads a target-endian record of 64 to 4096 bytes, checks
extension bytes, and converts the stack base and size into the initial
stack pointer. Pthread clones use the thread path. SIGCHLD forks and
vfork-style spawns use the staged child path with optional TID stores,
CLEAR_SIGHAND and a close-on-exec pidfd. Unsupported sharing patterns
give ENOSYS. The Linux adapter also routes
[epoll_pwait2](desktop-abi.md), [FIOCLEX and FIONCLEX](../abi/linux-pipes.md)
and [socket FIONREAD](network.md) through the existing services.

Linux synchronous user exceptions enter the ordinary signal frame builder
before the thread can resume. The architecture selects SIGILL, SIGTRAP,
SIGFPE or SIGBUS and the corresponding code and address. Alignment traps
bypass demand paging. A failed translation or protection check gives
SIGSEGV with MAPERR or ACCERR, or SIGBUS for a file backing error. A
blocked or ignored synchronous fault terminates the faulting process.
See the [fault matrix](../qualification/LINUX_PROGRAMS.md#linux-613-interface-checks).

The [bounded return](scheduler.md#bounded-return) applies to both
personalities and preserves the forced kernel-lock option.

| Calls | Completed return with a runnable peer |
| --- | --- |
| `getpid`, `gettid`, other admitted calls | Can keep the current pick up to the 125 µs competition check. A credited peer or a fresh wake can end it earlier. |
| `sched_yield` | Always returns to the picker. |
| Linux `getpriority`, `setpriority` | A changed nice value posts work to the running group. Permission and range rules are unchanged. |
| Linux `futex`, `futex_time64` | Private WAIT can return EAGAIN on a resident mismatch. A sole caller can supply a resident timeout. Its target layout and range are checked first. A match still goes through dispatch. |
| Linux private FUTEX_WAKE | A caller with siblings can complete the normal bucket wake on the pinned frame. Posted work ends the turn. An [alternating empty reply](../qualification/SYSCALL_RETURN.md#alternating-replies) can give way to a runnable sibling. |
| Linux `rt_sigprocmask` | A resident change can share the input and oldset translation on later x86_64 CPU 0 calls when both words fit one writable page. Delivery and recovery still take the ordinary path. |
| Linux `read`, `write` on an AF_UNIX stream socket pair | A sole caller can transfer up to 64 resident bytes. Partial write handling, rights retirement, waits and SIGPIPE use dispatch. |
| `poll`, Linux `ppoll` and `ppoll_time64` where available | On x86_64, a resident array on one writable page can receive all `revents` fields in one window. A single Linux eventfd can share that window with the input. Timeout, signal mask and readiness rules are unchanged. |
| Linux `epoll_wait`, unmasked `epoll_pwait` | A single ready level-triggered eventfd in an unshared set needs one locked sample. Edge, one-shot and multi-ready reports keep the ticketed finish. |
| Linux `pread64`, `pwrite64`, `fsync`, `fdatasync` | A sole caller can finish a one-chunk RAM transfer or regular RAM file sync on the pinned frame. Named shared-page RAM files qualify for writes and syncs. Writes claim the file and retain Linux append semantics. |
| `mmap`, Linux `mmap2` where available | A file mapping retains one description through the module, display and ordinary file checks. File mappings still require the kernel lock. |

The x86_64 SYSCALL stub switches to the owned stack, saves the return
PC and flags from RCX and R11 and writes the general registers directly
to the backend frame. It passes the stack capture address to the syscall
trap handler. Exceptions and IRQs keep their vector and error frames.
Both paths resume RCU before kernel service. Re-entry still validates
the user mapping, stack pointer, TLS bases and flags and uses IRETQ.
Direct Linux calls read only the required register words.

On x86_64 a pinned return borrows the CPU trap record until re-entry.
Small user copies check both leaves before touching either half of a
split value. Mask and monotonic clock transfers have fixed-width helpers.
All retain the translation window and live permission checks.

A sole Linux caller can also complete cached ext4 transfers and barriers
in the backend after FP spill. Stop and exec admission still apply. A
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

## Native interface and shared services

The native C header is `include/ok/uapi/syscall.h` (0.25.0).
`ok::syscall::Table` registers handlers in `src/core/kernel_syscalls.cpp`.
The x86_64 register decoder in `src/syscall/linux.cpp` exercises this
table. Its startup stubs include `PosixService::rseq` and
`signal_noop` in `src/posix/process.cpp`. Both return success without
installing state. Linux traps use the separate per-thread registration above.
See the profile table for available Linux forms of each operation.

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
  Linux sysinfo also advances the [load averages](procfs.md) on read and
  converts the scheduler's hundredths to 16 fractional bits.
- Linux `mmap` and `mmap2` accept stack and loader hints, NONBLOCK,
  FIXED_NOREPLACE and LOCKED. See [placement and limits](memory.md#linux-file-mappings).
- Linux `mlock`, `mlock2`, `munlock`, `mlockall` and `munlockall`
  enforce [RLIMIT_MEMLOCK](memory.md#memory-locking) in both pressure configurations.
- The kernel table has `ok_debug` (1024) and `load_module` (1025).
  The UAPI reserves both numbers. Native dispatch returns `-ENOSYS`
  (-38) before inspecting arguments, including for root.
  See [module authority](native-module-loader.md#authority).

Native parents can poll [child events](process-resources.md#native-child-events)
alongside other descriptors with `OK_SYS_CHILD_EVENTS` and `OK_SYS_POLL`.
Collection remains with `OK_SYS_WAIT4`.

[Native process jobs](process-jobs.md) add `OK_SYS_JOB_CREATE`,
`OK_SYS_JOB_FORK`, `OK_SYS_JOB_SIGNAL` and `OK_SYS_JOB_QUERY`. System
accounts outside a job can create one. A job fd reports readable while
the job has no live members.

Terminal ioctls, `/dev/ptmx` and `/dev/pts` opens, `OK_O_NOCTTY`, job-control
waits and native SIG_DFL/SIG_IGN dispositions (`ok/uapi/termios.h`
and `ok/uapi/job_control.h`) are described in the [terminal contract](tty.md).

Long scalar, vectored and positioned file calls can
[resume on a later pick](scheduler.md#file-syscall-continuations).
A locked call keeps its dispatch policy on resume. Linux also has
`preadv2`, `pwritev2`, `sendfile`, `copy_file_range`, `splice` and
provider-dependent `fallocate`. See [file limits](filesystem.md).

The Linux personality serves [getrusage, times, wait4 usage and CPU
clocks](process-resources.md#cpu-accounting), [pipe controls](../abi/linux-pipes.md),
[UNIX stream names, options and shutdown](../abi/linux-unix-pathname.md)
and [advisory file locks](desktop-abi.md#advisory-file-locks).
The [hosted Linux comparisons](../qualification/LINUX_DIFFERENTIAL.md)
check results, errors and observable state against a local x86_64 Linux host.

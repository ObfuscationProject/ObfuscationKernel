# Linux command line programs

This is a source comparison for ordinary static and dynamic musl builds and
the Linux Go and Rust runtimes. It assumes no tracer. Features vary by
version, build options and workload. The order prioritizes failures shared
by many programs, then failures that stop a particular workload, then
optional probes. **Present** means there is a handler for the stated use.
**Changed** identifies work in this slice. **Partial** gives the remaining
condition or limit. **Fallback** identifies a refusal that a caller can
handle. None of these states establishes guest execution.

The comparison covers i386, x86_64, aarch64, arm32, rv64, rv32,
loongarch64, mips O32, mips64 N64 and ppc32. Start at the generated
[`Operation` and profile numbers](../../include/ok/abi/linux_profile_data.hpp)
and [reverse dispatch](../../include/ok/abi/linux_dispatch.hpp). Check the
[bootstrap adapter](../../include/ok/user/linux_bootstrap.hpp) and
[file I/O path](../../include/ok/user/linux_file_io.hpp) against
[the runtime](../../src/user/runtime/). Holes in the primary table can
still reach the desktop, usage, msync, socketcall, Unix, TCP, UDP and
mmsg adapters. Use the selected ABI's constants, endian order, word
width and time layout. MIPS uses bases 4000 and 5000 and an error flag.
PPC also has a distinct error convention. The errno names below describe
what the caller sees.

## Common paths in priority order

| Reach and consequence | Linux interface needed | State and kernel behavior |
|---|---|---|
| All programs, before main | Static ET_EXEC or dynamic ET_EXEC/ET_DYN, PT_INTERP, auxiliary vector including AT_PHDR, AT_ENTRY, AT_BASE for a loader, AT_RANDOM, AT_PAGESZ, TLS | **Partial.** [ELF admission](LINUX_DYNAMIC_LOADER.md) selects Linux with EI_OSABI 3 and ABI version 1 on MIPS or 0 elsewhere. OSABI 0 still selects native. A fixed executable must fit the target user window. Ordinary unmarked or low-linked binaries, including some Go outputs, cannot be assumed runnable. The OS supplies the interpreter and libraries. |
| All, loader and allocation | brk, mmap/mmap2 PRIVATE, SHARED, ANONYMOUS, FIXED, POPULATE, mprotect read/write, RX, RELRO, munmap, mremap | **Changed.** Accept STACK, NORESERVE, NONBLOCK and legacy DENYWRITE/EXECUTABLE hints. LOCKED populates within the lock quota. GROWSDOWN gives EINVAL. Ignore anonymous fd and aligned offset. FIXED_NOREPLACE collides with EEXIST. Write-only requests use read/write translations. Aligned zero-length mprotect succeeds. W+X gives EACCES. Raw brk failure preserves the break. Shared files depend on the provider. |
| All, libc and exit | arch_prctl ARCH_SET_FS, set_thread_area or ARM private set_tls as appropriate, set_tid_address, set_robust_list, getpid/gettid, getuid/getgid and effective IDs, uname, prlimit64, exit/exit_group | **Present.** The bridge selects target entry points and ID widths. Linux TLS and actual entry into libc require a guest. |
| All, files and standard streams | open/openat AT_FDCWD, RDONLY, WRONLY, RDWR, LARGEFILE, CLOEXEC, CREAT, EXCL, TRUNC, APPEND, DIRECTORY, NOFOLLOW, PATH, fstat/newfstatat, statx, access/faccessat2, read/write, readv/writev, pread64/pwrite64, lseek/_llseek, close | **Present** for ordinary files. ILP32 uses the target large-file calls. VFS limits names to 255 bytes and paths to 4095. Seek DATA/HOLE on ordinary files gives EINVAL. See [open flags](../abi/linux-legacy-open.md) and [seek](../abi/linux-seek.md). |
| All, timeouts, timestamps and randomness | clock_gettime/getres with legacy and time64 forms, nanosleep, clock_nanosleep, getrandom, /dev/urandom | **Changed.** RAW, MONOTONIC_COARSE and BOOTTIME use monotonic time, REALTIME_COARSE and TAI use realtime with no configured TAI offset. Named CPU clocks use scheduler accounting. See the [sleep matrix](../modules/syscalls.md). Missing realtime gives EIO. GRND_NONBLOCK, RANDOM and INSECURE use the trusted source. RANDOM with INSECURE or unknown bits gives EINVAL. Missing entropy gives EAGAIN for a nonempty request. The OS must supply a source. |
| Most, cleanup and interrupts | rt_sigaction, rt_sigprocmask, rt_sigpending, rt_sigsuspend, rt_sigtimedwait, rt_sigreturn, rt_sigqueueinfo, rt_tgsigqueueinfo, kill, SA_RESTART, SA_SIGINFO, SA_ONSTACK, SIG_DFL, SIG_IGN | **Present** for the common signal paths. A caught signal interrupts ppoll on continue before a readiness rescan. Check queued values and foreign si_code rejection. Verify frame construction, restoration and restart on each target. |
| POSIX message queues | [mq_open, mq_unlink, mq_timedsend, mq_timedreceive, both time64 calls, mq_getsetattr and mq_notify](../modules/mqueue.md) | **Partial.** Named queues with descriptor sharing, poll, select, epoll, SIGEV_NONE, SIGEV_SIGNAL and the musl SIGEV_THREAD cookie exchange. No mqueue mount. |
| git, make, compilers, tmux, less, ssh, rsync and language subprocess APIs | fork, vfork, clone with SIGCHLD or VM + VFORK + SIGCHLD, execve/execveat including AT_EMPTY_PATH, wait4/waitid, WNOHANG, setpgid, setsid, getcwd, chdir, dup2/dup3, pipe/pipe2 CLOEXEC and NONBLOCK | **Present.** Fork copies the executable path. The VM loan ends at exec or exit. Subprocess progress, SIGCHLD, pipeline EOF and descriptor inheritance need guest checks. |
| Builds, repositories and copies | getdents64, mkdirat, readlinkat, linkat, symlinkat, renameat/renameat2, unlinkat, ftruncate, umask, chmod, chown, utimensat, fsync/fdatasync, statfs, flock, fcntl locks, mknodat S_IFIFO | **Partial.** Use a writable provider with these operations. Named [FIFOs](../abi/linux-pipes.md) support the make jobserver. Hard links, metadata changes, allocation and durability depend on the mount. |
| Pipelines, sockets and terminals | fcntl GETFD/SETFD, DUPFD_CLOEXEC, GETFL/SETFL, GETPIPE_SZ/SETPIPE_SZ, ioctl FIONBIO, FIONREAD, FIOCLEX, FIONCLEX | **Changed.** Close-on-exec ioctls affect one slot. NONBLOCK is shared. FIONREAD also reports connected Unix stream or TCP queued bytes and the next UDP datagram length. A TCP listener gives EINVAL. |
| tmux, curl, less, htop, ssh, rsync, Go, Rust | select/pselect6, poll/ppoll, epoll_create1 CLOEXEC, epoll_ctl ADD/MOD/DEL, IN/OUT/ERR/HUP/RDHUP/ET/ONESHOT, epoll_wait/pwait, eventfd2 NONBLOCK and CLOEXEC, timerfd | **Changed.** [epoll_pwait2](../modules/desktop-abi.md) uses number 441 plus the ABI base and a relative time64 timeout. Invalid nanoseconds or maxevents give EINVAL, inaccessible timeout gives EFAULT. Regular files can give EPERM on ADD. Signal mask support depends on the private poll mask configuration. |
| tmux, less, htop, ssh and interactive git | /dev/tty, /dev/ptmx, /dev/pts/N, O_NOCTTY, TCGETS, TCSETS/W/F, TCFLSH, TCXONC on PTYs, TIOCGWINSZ, TIOCSWINSZ, TIOCGPGRP, TIOCSPGRP, TIOCSCTTY, TIOCNOTTY, TIOCGPTN, TIOCSPTLCK | **Present** for [terminal and PTY operations](../modules/tty.md). Unsupported terminal requests such as TIOCGPTPEER require the pathname path after ENOTTY. Check controlling terminal handoff and foreground signal delivery. |
| git, curl, libevent, Go and Rust threads | clone VM + FS + FILES + SIGHAND + THREAD + SYSVSEM, optional SETTLS, PARENT_SETTID, CHILD_SETTID, CHILD_CLEARTID, DETACHED, futex WAIT/WAKE with PRIVATE_FLAG, sched_yield, thread exit | **Changed.** Go's raw 0x50f00 group and the clone and clone3 TLS/TID variants reach thread admission. Invalid THREAD/SIGHAND/VM dependencies, incompatible FS or thread namespace flags and incompatible PIDFD flags give EINVAL. Unsupported sharing patterns still give ENOSYS. At the process limit expect EAGAIN. |
| pthreads and sched probes | sched_getscheduler, sched_getparam, sched_getattr, sched_get_priority_min/max, sched_rr_get_interval, sched_setscheduler, sched_setparam, sched_setattr | **Partial.** [Time sharing](../modules/scheduler.md#time-fairness) with no real-time class. |
| Go, Rust, git workers, make and htop | sched_getaffinity, getcpu, /sys/devices/system/cpu/{possible,present,online,offline,kernel_max}, cpuN/online | **Present.** A raw affinity read returns one target word of effective online CPUs. Short or non-word-multiple sizes give EINVAL, a stale TID gives ESRCH and a bad output gives EFAULT. [CPU sysfs](../modules/sysfs.md) needs mounting. |
| ifconfig, ip and BusyBox network setup | AF_INET6 SIOCSIFADDR, SIOCDIFADDR, SIOCADDRT, SIOCDELRT and IPv4/IPv6 RTM_NEWADDR, RTM_DELADDR, RTM_NEWROUTE, RTM_DELROUTE | **Partial.** [Ethernet configuration](../modules/network.md#linux-interface-enumeration-and-socket-options) supports direct netlink bind, connect, socket names, scalar, vector, msg and mmsg I/O, readiness and root writes to the eth0 IPv6 sysctls. See the request and option limits there. |
| curl, ssh, remote git and rsync, Go and Rust networking | socket STREAM/DGRAM with CLOEXEC and NONBLOCK, connect, bind, listen, accept4, getsockname/getpeername, shutdown, sendto/recvfrom, sendmsg/recvmsg, sendmmsg/recvmmsg, MSG_NOSIGNAL, DONTWAIT, PEEK | **Partial.** IPv4 and configured IPv6, DNS over UDP or TCP, EINPROGRESS then readiness and SO_ERROR. TCP and UDP accept 0.0.0.0 and :: as local destinations. IPv6 starts v6-only and supports offline loopback. Supply resolver configuration, routes, certificates and time in the OS. |
| Datagram sockets | shutdown, listen, accept, accept4, poll, epoll | **Changed.** UDP shutdown persists across reconnect. An unconnected socket reports ENOTCONN while recording shutdown. Listen and accept give EOPNOTSUPP. See [UDP readiness](../modules/network.md). |
| TCP urgent data | sockatmark, SO_OOBINLINE, MSG_OOB | **Partial.** SIOCATMARK reports zero. SO_OOBINLINE is readable and writable. Connected MSG_OOB receive gives EINVAL and send gives EOPNOTSUPP. **Missing** urgent delivery and notification. |
| Same network clients | SOL_SOCKET SO_REUSEADDR, REUSEPORT, ERROR, TYPE, SNDBUF, RCVBUF, RCVTIMEO, SNDTIMEO, KEEPALIVE, IP_PKTINFO, TCP_NODELAY | **Partial.** [Network options](../modules/network.md) include IPv4 UDP packet info. Shared UDP binds prefer specific matches, then the latest SO_REUSEADDR bind or a stable peer hash for same-user SO_REUSEPORT. KEEPALIVE enables probes. TCP_KEEPIDLE, KEEPINTVL, KEEPCNT, QUICKACK, CORK, USER_TIMEOUT and a TCP_INFO prefix reach the transport. SO_LINGER gives ENOPROTOOPT. |
| tmux, ssh agent and multiplexing, local IPC | AF_UNIX STREAM, socketpair, bind/connect/accept, SO_PEERCRED, SO_PASSCRED, SO_SNDBUF/RCVBUF, SCM_RIGHTS, SCM_CREDENTIALS, MSG_CMSG_CLOEXEC | **Present** for the bounded [Unix message and pathname paths](../abi/linux-unix-pathname.md). Verify a real descriptor transfer and credentials across exec. |
| Go and Rust, preemption and fault handling | sigaltstack, pthread signal mask, gettid, tgkill, SIGURG, SIGSEGV, SIGBUS, SA_ONSTACK, SA_SIGINFO | **Present** for a running thread. The thread owns its alternate stack. A shared-VM thread starts with it disabled and inherits the mask. tgkill checks the group and TID, queues SI_TKILL and requests return work on the target CPU. Caught user signals remain pending across uninterruptible waits. Synchronous faults use the faulting thread's frame. A pending bit does not prove preemption. |
| Go arenas and large allocations | PROT_NONE, MAP_PRIVATE + ANONYMOUS, MAP_FIXED replacement, partial mprotect, munmap, madvise | **Changed.** Fresh [reservations](../modules/memory.md#linux-file-mappings) over 48 pages can use a single area. They count against RLIMIT_AS and virtual size. Commit charges backing by slice. DONTNEED and FREE discard private anonymous pages. HUGEPAGE, NOHUGEPAGE, DONTDUMP, DODUMP, COLD and PAGEOUT are validated hints. Holes give ENOMEM, unknown advice EINVAL. FREE on other backing gives EINVAL and DONTNEED there remains EOPNOTSUPP. |
| Compiler and runtime location, process monitors | readlink /proc/self/exe, /proc/self/fd/N, /dev/fd/N, /dev/stdin, /dev/stdout, /dev/stderr, /proc/PID/task/TID/{stat,status,statm,comm,cmdline} | **Changed.** [procfs](../modules/procfs.md) exposes live thread IDs and a checked executable path snapshot. Renaming or unlinking can invalidate the path. The command line is limited to 128 bytes. |
| Optional libc, file and runtime probes | openat O_TMPFILE, openat2, rseq, io_uring_setup, /sys/kernel/mm/transparent_hugepage/hpage_pmd_size, /proc/self/cgroup | **Fallback.** Valid writable TMPFILE on a directory gives EOPNOTSUPP, malformed flags EINVAL, missing path ENOENT, regular file ENOTDIR. Unrouted syscalls give ENOSYS. Absent pseudo-files give ENOENT. Use named files, openat, futex, epoll or ordinary pages where the caller permits. |

## Linux 6.13 interface checks

The state applies to the named use. **Works** means implemented in the
source. **Feature off** gives the error for an absent syscall, operation
or provider capability. **Missing** marks an observable difference even
if an application can recover. The baseline is the
[Linux 6.13 manual set](https://www.kernel.org/pub/linux/docs/man-pages/book/man-pages-6.13.pdf)
and the linked interfaces. Newer flags are outside this comparison.
The fault path comes first because a bad return can kill any executable.
The other rows start with shared startup and file operations, then
process, network and monitoring uses.

| Reach | Interface and Linux behavior | State in this tree |
|---|---|---|
| Every profile, especially Go, Rust and TinyCC | [sigaction](https://man7.org/linux/man-pages/man2/sigaction.2.html), SA_SIGINFO, SA_ONSTACK, rt_sigreturn | **Works** for a caught user fault with a usable stack. The fault record takes priority over pending asynchronous signals. Its address uses the target word size and byte order. A blocked or ignored synchronous fault terminates the process. |
| Trapping loads and atomics | [Unaligned accesses](https://docs.kernel.org/6.13/core-api/unaligned-memory-access.html), SIGBUS/BUS_ADRALN | **Works** for reported alignment traps. Use the data address on arm32 DFSR, aarch64 ESR/FAR, both RISC-V profiles, both MIPS profiles, LoongArch ALE and PPC IVOR5. MIPS SIGBUS is 10. x86 alignment check has no data address. Accesses completed by hardware need no signal. |
| Illegal instruction or breakpoint | [Signal sources](https://man7.org/linux/man-pages/man7/signal.7.html), SIGILL or SIGTRAP | **Works** for the decoded vectors in [linux_fault.hpp](../../src/user/runtime/linux_fault.hpp). Report PC and ILL_ILLOPC or a more specific code, TRAP_BRKPT, TRAP_TRACE or TRAP_HWBKPT. x86 UD2 gives ILL_ILLOPN and INT3 gives SI_KERNEL and a null address with the saved IP after the instruction. MIPS retains EPC for branch restart. |
| Arithmetic and access errors | SIGFPE, SIGSEGV and SIGBUS | **Works** for x86 integer divide, MIPS overflow, encoded divide/overflow breaks and reported floating-point exceptions. Decode saved status or syndrome for invalid, division, overflow, underflow and inexact results. There is no signal for a nontrapping arithmetic instruction. Translation and permission failures use SEGV_MAPERR and SEGV_ACCERR. File bus errors use BUS_ADRERR. **Missing** for ordinary snapshot pages past EOF which can give SIGSEGV. |
| All threaded programs | [tgkill](https://man7.org/linux/man-pages/man2/tgkill.2.html), kill, masks and [per-thread alternate stacks](https://man7.org/linux/man-pages/man2/sigaltstack.2.html) | **Works** for named live threads. A caught user signal queues on an uninterruptible wait without disarming it. Interruptible waits retain their restart or EINTR rules. A stale TID gives ESRCH. **Missing** for broadcast kill(-1), which still gives EOPNOTSUPP. |
| All libc builds | [set_tid_address](https://man7.org/linux/man-pages/man2/set_tid_address.2.html), [robust lists](https://man7.org/linux/man-pages/man2/get_robust_list.2.html), [execve](https://man7.org/linux/man-pages/man2/execve.2.html) | **Works** for the current thread. Exec retires the old robust list, clears the old TID registration and installs new TLS. Startup can register new addresses before main. |
| libc probes and identity checks | rseq, [membarrier](https://man7.org/linux/man-pages/man2/membarrier.2.html), [getgroups and setgroups](https://man7.org/linux/man-pages/man2/getgroups.2.html) | **Feature off** for rseq and membarrier, ENOSYS. **Works** for supplementary group membership, including size queries, legacy ID widths, EINVAL on short arrays and EPERM on unprivileged updates. **Missing** for lists over 32 groups. |
| Memory residency | mlock, mlock2, munlock, mlockall, munlockall | **Changed.** [Lock limits and ONFAULT](../modules/memory.md#memory-locking) apply with or without the pressure scanner. |
| All libc builds, compilers and shells | [getrlimit, setrlimit and prlimit64](https://man7.org/linux/man-pages/man2/getrlimit.2.html) | **Works** for 16 value pairs, legacy saturation and MIPS numbering. A live TID names its process. Bad resource or soft above hard gives EINVAL, forbidden changes EPERM and an unknown task ESRCH. **Missing** enforcement outside AS, DATA, STACK, NOFILE and NPROC. |
| All pathname users | [O_PATH](https://man7.org/linux/man-pages/man2/open.2.html), [faccessat2](https://man7.org/linux/man-pages/man2/access.2.html), [statx](https://man7.org/linux/man-pages/man2/statx.2.html) | **Works** for path-only directory references, metadata, duplication, EMPTY_PATH, EACCESS and SYMLINK_NOFOLLOW. Data I/O on a path descriptor gives EBADF. Unavailable statx fields stay outside the returned mask. Reserved mask or invalid flags give EINVAL. **Missing** Linux magic-link reopening through procfs. |
| git, make, gcc, rsync | [renameat2](https://man7.org/linux/man-pages/man2/rename.2.html) | **Works** for ordinary replacement and NOREPLACE with EEXIST on collision. **Feature off** for EXCHANGE and WHITEOUT, EINVAL on these providers. Unknown and incompatible flags also give EINVAL. |
| git, make, ssh, compilers, Go and Rust | [clone and clone3](https://man7.org/linux/man-pages/man2/clone.2.html) | **Works** for SIGCHLD fork, VM + VFORK spawn with optional CLEAR_SIGHAND, process PIDFD and pthread VM + FS + FILES + SIGHAND + THREAD with SYSVSEM, SETTLS and TID stores. clone3 uses a stack base and size. Short records give EINVAL, oversize or nonzero unknown tails E2BIG, unreadable records EFAULT. **Missing** general namespace, thread pidfd and arbitrary sharing combinations. Unsupported sharing returns ENOSYS. |
| Subprocess libraries | [pidfd_open](https://man7.org/linux/man-pages/man2/pidfd_open.2.html), [pidfd_send_signal](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html), [waitid](https://man7.org/linux/man-pages/man2/wait.2.html) | **Works** for process handles, NONBLOCK, signal zero, ordinary signals and P_PIDFD with WEXITED, WNOWAIT and WNOHANG. A nonblocking wait without a result gives EAGAIN unless WNOHANG is set. **Missing** PIDFD_THREAD, nonzero send scope flags and arbitrary supplied siginfo. |
| Shells, ssh, build and language workers | [close_range](https://man7.org/linux/man-pages/man2/close_range.2.html), [prctl names](https://man7.org/linux/man-pages/man2/PR_SET_NAME.2const.html), [PDEATHSIG](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html) | **Works** for inclusive bounds, CLOEXEC, UNSHARE on a private process table, 15-byte thread names and GET/SET_PDEATHSIG. The creating thread's death triggers process delivery. Fork clears the setting and ordinary exec preserves it. **Missing** independent file-table unshare within a thread group and child subreapers. |
| git, Go, Rust and rsync | [preadv2 and pwritev2](https://man7.org/linux/man-pages/man2/readv.2.html) | **Works** for split offsets, -1 shared position, HIPRI hint, DSYNC, SYNC, APPEND and NOAPPEND. Conflicting append bits give EINVAL. **Feature off** for NOWAIT and ATOMIC on these providers, EOPNOTSUPP. |
| Go, Rust and local transfers | [copy_file_range](https://man7.org/linux/man-pages/man2/copy_file_range.2.html), [sendfile](https://man7.org/linux/man-pages/man2/sendfile.2.html), [splice](https://man7.org/linux/man-pages/man2/splice.2.html) | **Works** for regular file ranges, file to stream and plain pipe to/from file. Explicit offsets advance independently. Overlap gives EINVAL, disallowed mount crossings EXDEV, pipe offsets ESPIPE and NONBLOCK backpressure EAGAIN. MOVE, MORE and GIFT are hints. **Missing** pipe-to-pipe splice, currently EINVAL. |
| git, rsync and shared-file users | [fallocate](https://man7.org/linux/man-pages/man2/fallocate.2.html) | **Works** for allocation, KEEP_SIZE and PUNCH_HOLE with KEEP_SIZE on journalled ext4, fixed RAM and bounded shared files. ZERO_RANGE with optional KEEP_SIZE works on ext4 and fixed RAM. Punch releases full ext4 blocks and unaliased, unpinned shared pages. Fixed RAM buffers retain their backing. **Feature off** for collapse, insert, unshare, shared ZERO_RANGE, live mapped ext4 pages and unsupported providers, EOPNOTSUPP. Ext4 changes must fit one journal transaction.
| Temporary storage and IPC | [memfd_create](https://man7.org/linux/man-pages/man2/memfd_create.2.html) and [seals](https://man7.org/linux/man-pages/man2/F_GET_SEALS.2const.html) | **Works** for CLOEXEC, ALLOW_SEALING, SEAL, SHRINK, GROW, WRITE and FUTURE_WRITE. Old shared mappings retain write eligibility with FUTURE_WRITE. New ones cannot gain it. **Missing** EXEC and NOEXEC_SEAL (EINVAL). HUGETLB is refused with EOPNOTSUPP. |
| Repository and cache locks | [flock](https://man7.org/linux/man-pages/man2/flock.2.html), [record and OFD locks](https://man7.org/linux/man-pages/man2/fcntl_locking.2.html) | **Works** for SH, EX, NB and UN, classic and OFD GETLK, SETLK and SETLKW. OFD uses a wide range and zero input PID. It reports owner -1, conflicts with classic locks and survives duplicate closes until last release. Conflicts give EAGAIN for a nonblocking setter. Blocking OFD requests support EINTR and SA_RESTART. |
| curl, ssh, remote git, rsync, Go and Rust | [TCP options](https://man7.org/linux/man-pages/man7/tcp.7.html) | **Works** for NODELAY, CORK, QUICKACK, USER_TIMEOUT, KEEPALIVE, KEEPIDLE, KEEPINTVL and KEEPCNT. TCP_INFO returns up to 104 bytes with state, MSS, RTO, RTT, variance, flight, windows and retries. **Missing** later fields, some counters and SO_LINGER (ENOPROTOOPT). See [transport details](../modules/network.md). |
| htop and runtime probes | [System proc files](https://docs.kernel.org/6.13/filesystems/proc.html) | **Works** for stat, meminfo, loadavg, uptime and cpuinfo. **Missing** measured load averages, hardware feature flags and some memory counters. Zeroes stand in for untracked values. |
| htop and language runtimes | [Process files](https://docs.kernel.org/6.13/filesystems/proc.html) | **Works** for self or PID status, statm, stat, comm, cmdline, fd, limits, maps, environ, mountinfo and auxv. Private records require access. **Missing** full map file details, exact mount options and command bytes past 128. See [procfs](../modules/procfs.md). |
| htop and optional startup probes | [Kernel sysctls](https://docs.kernel.org/6.13/admin-guide/sysctl/kernel.html), [VM sysctls](https://docs.kernel.org/6.13/admin-guide/sysctl/vm.html) | **Works** for read-only pid_max, random/boot_id, random/uuid and overcommit_memory. Boot ID is stable after initialization. UUID needs entropy. The VM value is 0. **Missing** writable sysctls, other random controls and Linux commit accounting. |
| PostgreSQL and older X clients | shmget, shmat, shmdt, shmctl | **Bounded.** SHM_RDONLY, SHM_RND and SHM_REMAP. Removal defers release until the last detach. No huge pages, SHM_EXEC or SHM_LOCK. |
| Process synchronization | semget, semop, semtimedop, semtimedop_time64, semctl | **Bounded.** Atomic vectors, SEM_UNDO and interruptible waits. Check timeouts and removal during contention. |
| Local message passing | msgget, msgsnd, msgrcv, msgctl | **Bounded.** Selection by type, MSG_EXCEPT, MSG_NOERROR and MSG_COPY. Verify blocked senders and receivers. |
| ipcs and ipcrm | /proc/sysvipc/{shm,sem,msg}, /proc/sys/kernel/{shmmax,shmall,shmmni,sem,msgmax,msgmnb,msgmni} | **Present** for read-only inventory and limits. |

System V IPC uses [bounded tables and shared-file pages](../modules/sysv-ipc.md). IPC_STAT, IPC_SET, IPC_RMID, IPC_INFO, per-class INFO, indexed STAT and STAT_ANY use target layouts. The ipc multiplexer is available on i386, MIPS O32 and PPC. Check permissions, fork, exec, interruption and cleanup in guests.

## Programs and first guest checks

Each row inherits the applicable common paths above, including libc file,
clock, signal and descriptor operations. Listed signal names omit the SIG
prefix. A dash means the ordinary local workload has no additional
requirement in that column. Optional features are called out separately.

| Workload | Additional calls, flags and ioctls | Files and socket options | Signals | State and what to exercise |
|---|---|---|---|---|
| GNU make | stat and directory scans, getcwd, access X_OK, fork or posix_spawn, execve, waitpid via wait4, pipe2, dup2, fcntl NONBLOCK and CLOEXEC, mkfifo via mknodat, poll, pselect, sigprocmask, getloadavg via sysinfo or procfs | /bin/sh, writable temporary directory, /proc/loadavg for load limiting. No socket options | CHLD, INT, QUIT, HUP, TERM, PIPE | **Partial.** Run a recursive parallel build with both pipe and FIFO jobservers, fail a recipe and interrupt a child. Load averages remain zero. |
| GCC driver, cc1, assembler and linker | readlink, access, stat, mmap private input, brk, getrlimit, getrusage, times, fadvise, mkstemp with CREAT and EXCL, pipe, vfork/exec, wait4, rename and unlink | /proc/self/exe for prefix discovery, /dev/null, headers, specs, as, ld and startup objects. No socket options | CHLD, PIPE, INT, HUP, TERM, XCPU, SEGV | **Changed, capacity dependent.** Check compiler relocation, compile a multi-file program with -pipe, link and execute it. Fixed output addresses, RAM and the user window can limit the build. |
| TinyCC | openat, fstat, mmap, read, lseek, mprotect, write, chmod, close, optional dlopen or fork/exec | /proc/self/exe for resource discovery where used, libtcc1 and headers. No socket options | INT, SEGV, BUS, FPE, ILL for in-process runs | **Partial.** Compile and link a file, then run the output. A build of -run requiring writable executable memory will fail with EACCES. |
| git | lock files with CREAT and EXCL, rename, link, fsync, chmod, lstat, readlink, getdents64, mmap private packfiles, pread, fcntl locks, pipe, dup2, wait4, pthread/futex, optional inotify and TCGETS | /proc/self/exe for relocatable builds, /dev/null, /dev/tty. Local operations need no network. HTTPS and SSH inherit the rows below | CHLD, PIPE, INT, HUP, QUIT, TERM, WINCH | **Partial.** On a writable root test init, add, commit, status, diff, repack, clone and a pager. Check long object names, atomic index replacement and worker teardown. |
| less | lseek or ESPIPE, read, poll, fcntl, TCGETS, TCSETSW/F, TIOCGWINSZ, TIOCGPGRP, optional fork/exec for shell escapes | /dev/tty and terminfo. No special procfs, sysfs or socket options | WINCH, INT, TSTP, CONT, TTIN, TTOU, TERM, PIPE | **Present in source.** Page both a file and a pipe. Resize, suspend, resume and check restoration of the terminal mode. |
| tmux with libevent | setsid, socketpair, AF_UNIX sendmsg/recvmsg, SCM_RIGHTS, nonblocking accept, epoll or poll, eventfd or pipe, timerfd, FIONREAD, FIONBIO, FIOCLEX, TIOCGPTN, TIOCSPTLCK, TIOCSCTTY, TIOCSPGRP, TCSETS, TIOCSWINSZ | /dev/ptmx, /dev/pts/N, /dev/tty, terminfo, writable Unix socket directory. SO_PEERCRED, SO_SNDBUF/RCVBUF. /proc/PID/cwd is optional for pane paths | CHLD, WINCH, HUP, INT, TERM, TSTP, CONT, PIPE, USR1, USR2 | **Changed, partial.** Start server and client, pass the terminal fd, create two panes, resize and reattach. Pane cwd discovery through procfs is absent. |
| curl with TLS and musl DNS | getrandom, clock_gettime, pthread for threaded resolver, socket, sendto/recvfrom or mmsg, connect NONBLOCK, getsockopt, poll, FIONBIO, sendmsg NOSIGNAL, shutdown | /etc/hosts, /etc/resolv.conf, CA files, /dev/urandom. SO_ERROR, KEEPALIVE, SNDBUF/RCVBUF, TCP_NODELAY. Optional TCP_KEEP*, TCP_INFO and IP_TOS | PIPE, ALRM in synchronous resolver builds, INT | **Partial.** Fetch from a name over IPv4 and configured IPv6, check certificate time, refusal and timeout. Transfer tuning can be refused. No mandatory procfs or sysfs. |
| OpenSSH client | getrandom, getuid, stat and permissions, openat, fcntl, socket, connect, poll/ppoll, readv/writev, TCGETS, TCSETSF, TIOCGWINSZ, optional Unix agent and control socket with SCM_RIGHTS | /dev/tty, /dev/urandom, host and user configuration. SO_ERROR, KEEPALIVE, TCP_NODELAY, optional IP_TOS/IPV6_TCLASS, SO_PEERCRED. No mandatory procfs or sysfs | WINCH, CHLD, PIPE, HUP, TERM, INT, QUIT, TSTP, CONT | **Partial.** Exercise noninteractive and PTY clients against a test service. Verify terminal restore, a resize and an agent connection. Check keepalive timers and optional QoS fallback. |
| rsync | getdents64, lstat, readlink, symlink, link, mmap or read, seek, ftruncate, chmod, chown, utimensat, rename, unlink, socketpair or pipe, wait4, poll, optional fallocate | Local copy needs no procfs or sysfs. Remote shell uses ssh. Daemon mode adds TCP, SO_ERROR, KEEPALIVE and buffers | CHLD, PIPE, INT, HUP, TERM, USR1, USR2, ALRM | **Partial.** Copy locally twice, compare metadata and links, then try a remote shell. ACLs, xattrs, O_NOATIME and extent-aware sparse copies are outside the ordinary path. |
| htop with ncurses | getdents64, openat/read/readlink, sysinfo, sysconf via affinity, getpriority/setpriority, kill, nanosleep, poll, TCGETS, TCSETS, TIOCGWINSZ | /proc/{stat,meminfo,loadavg,uptime,version}, /proc/PID/{stat,statm,status,comm,cmdline,exe,task}, CPU sysfs above, terminfo. No socket options | WINCH, INT, TERM, TSTP, CONT and the selected target signal | **Changed, partial.** Compare live threads, CPU, RSS and virtual size. CPU records, pid_max, maps and environment are available. smaps, per-process io and cgroup data are absent. Check the selected version's startup probes and unavailable columns. |
| Go, including pure Go | raw clone 0x50f00, optional TLS, futex PRIVATE, sigaltstack per M, tgkill, sched_getaffinity, getrandom, mmap hint and fixed commit, madvise DONTNEED/FREE/HUGEPAGE/NOHUGEPAGE, epoll ET with RDHUP, eventfd, nanosleep, prlimit64 | /proc/self/exe, /proc/self/fd, optional /proc/self/maps, cgroup and huge-page probes. net uses SO_ERROR, REUSEADDR, KEEPALIVE, TCP_NODELAY and optional keepalive tuning | URG for preemption, PROF for profiling, PIPE, SEGV, BUS, ILL, FPE, INT, TERM | **Changed, partial.** Check an admitted binary with busy goroutines, GC under allocation pressure, timers and loopback netpoll. Large metadata mappings, high hints, cgroup discovery and real preemption need guest observation. |
| Rust with musl std | pthread clone, futex WAIT/WAKE PRIVATE, sigaltstack and guard pages, mmap STACK, mprotect, getrandom, sched_getaffinity, clock_gettime, fcntl, spawn/wait. Async runtimes add eventfd and epoll ET | /proc/self/exe, optional /proc/self/maps and CPU quota files. std::net uses SO_ERROR, REUSEADDR, timeouts and TCP_NODELAY. FIONBIO for nonblocking sockets | PIPE usually ignored, SEGV, BUS, CHLD, INT | **Changed, partial.** Check current_exe, available_parallelism, guarded worker stacks, join, randomness, spawn and a socket wake. Async runtime behavior depends on the chosen backend. |

## Coverage and integration

- [Hosted program calls](../../tests/host/linux_program_calls.hpp) run through
  the [file I/O model](../../tests/host/linux_file_io_equivalence_tests.cpp)
  with all ten register and memory codecs. They cover return and refusal
  paths, clock records, entropy flags, mapping flags, clone admission,
  clone3 lengths and flags, proc records, splice offsets, OFD ownership,
  epoll timeout decoding, descriptor ioctls and queue lengths. The models
  use a host kernel configuration and simulated user memory.
- [Production signals](../../tests/host/native_signal_production_tests.cpp)
  checks fault classification and siginfo layouts across profiles,
  synthetic x86_64 handler entry, pidfd publication and parent death.
  [Job control](../../tests/host/native_job_control_tests.cpp) and
  [process signals](../../tests/host/native_process_signal_tests.cpp)
  check sends during waits. [TCP transport](../../tests/host/tcp_transport_tests.cpp)
  exercises acknowledgment, cork, keepalive and timeout deadlines.
- The [temporary mask model](../../tests/host/native_poll_temporary_mask_tests.cpp)
  checks interruption of a timed epoll_pwait2, the saved signal mask and
  the result after sigreturn on a synthetic x86_64 trap.
- [VM](../../tests/host/native_vm_tests.cpp) covers sparse ranges, first
  fit, replacement, protection, rollback, advice and accounting.
  [procfs](../../tests/host/procfs_tests.cpp) covers executable links, task
  traversal, access checks and disappearing tasks.
- Build [programs.c](../../tests/linux/programs.c) with
  `cc -O2 -pthread tests/linux/programs.c -o programs` and again with
  `-static`. Run on current Linux and package both musl builds through
  the paired OS. The worker spins without syscalls until SIGURG runs on
  its own alternate stack. The probe also checks a 64 MiB reservation,
  page replacement and discard, epoll edge consumption, descriptor flags,
  a Unix stream queue, entropy, affinity, clocks and self links. A build
  without SYS_epoll_pwait2 skips that raw call. Older kernels can return
  ENOSYS there. The probe also handles instruction and alignment faults,
  reads proc records, checks thread names and parent death settings,
  probes clone3 and pidfds, re-execs through /proc/self/exe to check TLS
  registrations, transfers pipe and memfd data and checks TCP options.
  Use `--no-inet` only on a filtered host that denies AF_INET socket
  creation. Run the default probe in guests. Run the separate
  `fault_containment.c` reproducer from the caller's guest inputs too,
  checking signal number, code, address and continuation on each target.
- Boot standalone kernels and verify paired OS SDK consumption for all
  profiles and modes. Mount devfs, procfs and sysfs, provide entropy and
  a clock, and run the probe on one and multiple CPUs before the program
  workloads above. Keep guest and hardware receipts in ObfuscationEvidence.

## Exported layout

The follow-up keeps the module ABI number and C UAPI unchanged. Rebuild
the SDK and its consumers together. The following C++ types change.

| Area | Layout or interface change |
|---|---|
| Scheduler | `ThreadControlBlock` adds parent_death_signal and `ProcessControlBlock` adds the creator TID. `ResourceLimits` stores Linux value pairs. `ProcessResources` adds `ExecVectors`. Embedded blocks and process slots follow their sizes. `PipeBuffer` adds a read reservation bit. `RecordLock::owner` becomes an opaque pointer of the same width. |
| Files | `PageMapping` packs private_anonymous and sealed_readonly bits together. `linux_file_io::FileCopy` adds nonblocking state and a pipe reader pointer. Descriptor reservation, shared memory, RAM allocation and pipe read interfaces gain operations or parameters. |
| Process and signal | `linux_bootstrap::ForkAttributes` carries staged fork arguments. MIPS capture enums append synchronous. Signal addresses reuse the existing value field. No frame or pending record grows. |
| procfs | `ProcSource` adds detail and random callbacks and a machine name. `ProcFileSystem` adds root and control nodes and boot UUID state. Each `Entry` has five more file nodes. Kind ordinals change. `ProcText` and `ProcDetail` are exposed to the provider. |
| Networking | `TcpSocketOptions`, stream records and snapshots add transport settings. `tcp::Connection` adds timers and counters. `tcp::Snapshot` gains timing, MSS, probe and retransmit fields. Inline tables and service owners follow the new layouts. The dynamic control block still fits the 1024-byte slab class on hosted x86_64. |

### Batch 5 sockets and file ranges

The module ABI stays at 108. Rebuild SDK users with the matching headers.

| Area | Layout or interface change |
|---|---|
| UDP | `NativeUdpReadiness` and the embedded `NativeUdpService::Socket` add read and write shutdown bits. The socket also records bind order. `ReadyEvents` adds the read-hangup mask. |
| TCP | `TcpSocketOptions` adds `oob_inline`, also present in stream records and snapshots. |
| File providers | `fs::Node` appends the virtual `allocate_range` operation. `Ext4Node` overrides it. Rebuild all derived providers. |
| Shared files | `SharedMemoryFiles::FileInfo` adds the allocated page count. The internal file record counts holes. `page` can allocate a frame and `allocate_to` takes the range start. |

### Earlier program slice

`sched::ProcessControlBlock` gains an executable path of type
`FixedString<path_capacity>`. This increases the PCB and any inline
`BasicProcessSlot` instantiation. The scheduler uses external slots, whose
pointer layout stays the same. Allocate PCBs at the new size. `fs::ProcProcess` adds a TID.
`fs::ProcSource` adds executable and task callbacks.
`fs::ProcFileSystem::Entry` adds a TID and two nodes, increasing the
filesystem object and changing internal node kind ordinals.
`memory::PagePermission` gains a bit. The MemoryMap method, ioctl and
syscall constants add no fields. The generated profile records, C UAPI
and module ABI number are unchanged. Rebuild both SDK producer and
consumer together at integration.

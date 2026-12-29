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
| All, loader and allocation | brk, mmap/mmap2 PRIVATE, SHARED, ANONYMOUS, FIXED, POPULATE, mprotect read/write, RX, RELRO, munmap, mremap | **Changed.** Accept STACK, NORESERVE and legacy DENYWRITE/EXECUTABLE hints. Ignore anonymous fd and aligned offset. FIXED_NOREPLACE collides with EEXIST. Write-only requests use read/write translations. Aligned zero-length mprotect succeeds. W+X gives EACCES. Raw brk failure preserves the break. Shared files depend on the provider. |
| All, libc and exit | arch_prctl ARCH_SET_FS, set_thread_area or ARM private set_tls as appropriate, set_tid_address, set_robust_list, getpid/gettid, getuid/getgid and effective IDs, uname, prlimit64, exit/exit_group | **Present.** The bridge selects target entry points and ID widths. Linux TLS and actual entry into libc require a guest. |
| All, files and standard streams | open/openat AT_FDCWD, RDONLY, WRONLY, RDWR, LARGEFILE, CLOEXEC, CREAT, EXCL, TRUNC, APPEND, DIRECTORY, NOFOLLOW, PATH, fstat/newfstatat, statx, access/faccessat2, read/write, readv/writev, pread64/pwrite64, lseek/_llseek, close | **Present** for ordinary files. ILP32 uses the target large-file calls. VFS limits names to 255 bytes and paths to 4095. Seek DATA/HOLE on ordinary files gives EINVAL. See [open flags](../abi/linux-legacy-open.md) and [seek](../abi/linux-seek.md). |
| All, timeouts, timestamps and randomness | clock_gettime/getres with legacy and time64 forms, nanosleep, clock_nanosleep, getrandom, /dev/urandom | **Changed.** RAW, MONOTONIC_COARSE and BOOTTIME use monotonic time, REALTIME_COARSE uses realtime. CPU clocks use scheduler accounting. Missing realtime gives EIO. GRND_NONBLOCK, RANDOM and INSECURE use the trusted source. RANDOM with INSECURE or unknown bits gives EINVAL. Missing entropy gives EAGAIN for a nonempty request. The OS must supply a source. |
| Most, cleanup and interrupts | rt_sigaction, rt_sigprocmask, rt_sigpending, rt_sigsuspend, rt_sigtimedwait, rt_sigreturn, kill, SA_RESTART, SA_SIGINFO, SA_ONSTACK, SIG_DFL, SIG_IGN | **Present** for the common signal paths. A caught signal can interrupt poll or a wait with EINTR. Verify frame construction, restoration and restart on each target. |
| git, make, compilers, tmux, less, ssh, rsync and language subprocess APIs | fork, vfork, clone with SIGCHLD or VM + VFORK + SIGCHLD, execve/execveat including AT_EMPTY_PATH, wait4/waitid, WNOHANG, setpgid, setsid, getcwd, chdir, dup2/dup3, pipe/pipe2 CLOEXEC and NONBLOCK | **Present.** Fork copies the executable path. The VM loan ends at exec or exit. Subprocess progress, SIGCHLD, pipeline EOF and descriptor inheritance need guest checks. |
| Builds, repositories and copies | getdents64, mkdirat, readlinkat, linkat, symlinkat, renameat/renameat2, unlinkat, ftruncate, umask, chmod, chown, utimensat, fsync/fdatasync, statfs, flock, fcntl locks, mknodat S_IFIFO | **Partial.** Use a writable provider with these operations. Named [FIFOs](../abi/linux-pipes.md) support the make jobserver. Hard links, metadata changes, allocation and durability depend on the mount. |
| Pipelines, sockets and terminals | fcntl GETFD/SETFD, DUPFD_CLOEXEC, GETFL/SETFL, GETPIPE_SZ/SETPIPE_SZ, ioctl FIONBIO, FIONREAD, FIOCLEX, FIONCLEX | **Changed.** Close-on-exec ioctls affect one slot. NONBLOCK is shared. FIONREAD also reports connected Unix stream or TCP queued bytes and the next UDP datagram length. A TCP listener gives EINVAL. |
| tmux, curl, less, htop, ssh, rsync, Go, Rust | select/pselect6, poll/ppoll, epoll_create1 CLOEXEC, epoll_ctl ADD/MOD/DEL, IN/OUT/ERR/HUP/RDHUP/ET/ONESHOT, epoll_wait/pwait, eventfd2 NONBLOCK and CLOEXEC, timerfd | **Changed.** [epoll_pwait2](../modules/desktop-abi.md) uses number 441 plus the ABI base and a relative time64 timeout. Invalid nanoseconds or maxevents give EINVAL, inaccessible timeout gives EFAULT. Regular files can give EPERM on ADD. Signal mask support depends on the private poll mask configuration. |
| tmux, less, htop, ssh and interactive git | /dev/tty, /dev/ptmx, /dev/pts/N, O_NOCTTY, TCGETS, TCSETS/W/F, TCFLSH, TIOCGWINSZ, TIOCSWINSZ, TIOCGPGRP, TIOCSPGRP, TIOCSCTTY, TIOCNOTTY, TIOCGPTN, TIOCSPTLCK | **Present** for [terminal and PTY operations](../modules/tty.md). Unsupported terminal requests such as TIOCGPTPEER require the pathname path after ENOTTY. Check controlling terminal handoff and foreground signal delivery. |
| git, curl, libevent, Go and Rust threads | clone VM + FS + FILES + SIGHAND + THREAD + SYSVSEM, optional SETTLS, PARENT_SETTID, CHILD_SETTID, CHILD_CLEARTID, DETACHED, futex WAIT/WAKE with PRIVATE_FLAG, sched_yield, thread exit | **Changed.** Go's raw 0x50f00 group and musl's TLS/TID variants reach thread admission. Invalid THREAD/SIGHAND/VM dependencies, incompatible FS or thread namespace flags and incompatible PIDFD flags give EINVAL. Unsupported sharing patterns still give ENOSYS. At the process limit expect EAGAIN. |
| Go, Rust, git workers, make and htop | sched_getaffinity, getcpu, /sys/devices/system/cpu/{possible,present,online,offline,kernel_max}, cpuN/online | **Present.** A raw affinity read returns one target word of effective online CPUs. Short or non-word-multiple sizes give EINVAL, a stale TID gives ESRCH and a bad output gives EFAULT. [CPU sysfs](../modules/sysfs.md) needs mounting. |
| curl, ssh, remote git and rsync, Go and Rust networking | socket STREAM/DGRAM with CLOEXEC and NONBLOCK, connect, bind, listen, accept4, getsockname/getpeername, shutdown, sendto/recvfrom, sendmsg/recvmsg, sendmmsg/recvmmsg, MSG_NOSIGNAL, DONTWAIT, PEEK | **Partial.** IPv4 and configured IPv6, DNS over UDP or TCP, EINPROGRESS then readiness and SO_ERROR. IPv6 requires an interface and is v6-only. Supply resolver configuration, routes, certificates and time in the OS. |
| Same network clients | SOL_SOCKET SO_REUSEADDR, REUSEPORT, ERROR, TYPE, SNDBUF, RCVBUF, RCVTIMEO, SNDTIMEO, KEEPALIVE, IP_PKTINFO, TCP_NODELAY | **Partial.** [Network options](../modules/network.md) include IPv4 UDP packet info. KEEPALIVE stores a preference. TCP_KEEPIDLE, KEEPINTVL, KEEPCNT, QUICKACK, USER_TIMEOUT and SO_LINGER give ENOPROTOOPT. Clients requiring the option need a fallback. |
| tmux, ssh agent and multiplexing, local IPC | AF_UNIX STREAM, socketpair, bind/connect/accept, SO_PEERCRED, SO_PASSCRED, SO_SNDBUF/RCVBUF, SCM_RIGHTS, SCM_CREDENTIALS, MSG_CMSG_CLOEXEC | **Present** for the bounded [Unix message and pathname paths](../abi/linux-unix-pathname.md). Verify a real descriptor transfer and credentials across exec. |
| Go and Rust, preemption and fault handling | sigaltstack, pthread signal mask, gettid, tgkill, SIGURG, SIGSEGV, SIGBUS, SA_ONSTACK, SA_SIGINFO | **Present** for a running thread. The thread owns its alternate stack. A shared-VM thread starts with it disabled and inherits the mask. tgkill checks the group and TID, queues SI_TKILL and requests return work on the target CPU. Some blocked states still refuse delivery with EOPNOTSUPP. A pending bit does not prove preemption. |
| Go arenas and large allocations | PROT_NONE, MAP_PRIVATE + ANONYMOUS, MAP_FIXED replacement, partial mprotect, munmap, madvise | **Changed.** Fresh [reservations](../modules/memory.md#linux-file-mappings) over 48 pages can use a single area. They count against RLIMIT_AS and virtual size. Commit charges backing by slice. DONTNEED and FREE discard private anonymous pages. HUGEPAGE, NOHUGEPAGE, DONTDUMP, DODUMP, COLD and PAGEOUT are validated hints. Holes give ENOMEM, unknown advice EINVAL. FREE on other backing gives EINVAL and DONTNEED there remains EOPNOTSUPP. |
| Compiler and runtime location, process monitors | readlink /proc/self/exe, /proc/self/fd/N, /dev/fd/N, /proc/PID/task/TID/{stat,status,statm,comm,cmdline} | **Changed.** [procfs](../modules/procfs.md) exposes live thread IDs and a checked executable path snapshot. Renaming or unlinking can invalidate the path. The command line is limited to 128 bytes. |
| Optional libc, file and runtime probes | openat O_TMPFILE, openat2, clone3, rseq, io_uring_setup, /sys/kernel/mm/transparent_hugepage/hpage_pmd_size, /proc/self/cgroup | **Fallback.** Valid writable TMPFILE on a directory gives EOPNOTSUPP, malformed flags EINVAL, missing path ENOENT, regular file ENOTDIR. Unrouted syscalls give ENOSYS. Absent pseudo-files give ENOENT. Use named files, openat, clone, futex, epoll or ordinary pages where the caller permits. |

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
| curl with TLS and musl DNS | getrandom, clock_gettime, pthread for threaded resolver, socket, sendto/recvfrom or mmsg, connect NONBLOCK, getsockopt, poll, FIONBIO, sendmsg NOSIGNAL, shutdown | /etc/hosts, /etc/resolv.conf, CA files, /dev/urandom. SO_ERROR, KEEPALIVE, SNDBUF/RCVBUF, TCP_NODELAY. Optional TCP_KEEP* and IP_TOS | PIPE, ALRM in synchronous resolver builds, INT | **Partial.** Fetch from a name over IPv4 and configured IPv6, check certificate time, refusal and timeout. Transfer tuning can be refused. No mandatory procfs or sysfs. |
| OpenSSH client | getrandom, getuid, stat and permissions, openat, fcntl, socket, connect, poll/ppoll, readv/writev, TCGETS, TCSETSF, TIOCGWINSZ, optional Unix agent and control socket with SCM_RIGHTS | /dev/tty, /dev/urandom, host and user configuration. SO_ERROR, KEEPALIVE, TCP_NODELAY, optional IP_TOS/IPV6_TCLASS, SO_PEERCRED. No mandatory procfs or sysfs | WINCH, CHLD, PIPE, HUP, TERM, INT, QUIT, TSTP, CONT | **Partial.** Exercise noninteractive and PTY clients against a test service. Verify terminal restore, a resize and an agent connection. Optional QoS and keepalive tuning may fail. |
| rsync | getdents64, lstat, readlink, symlink, link, mmap or read, seek, ftruncate, chmod, chown, utimensat, rename, unlink, socketpair or pipe, wait4, poll, optional fallocate | Local copy needs no procfs or sysfs. Remote shell uses ssh. Daemon mode adds TCP, SO_ERROR, KEEPALIVE and buffers | CHLD, PIPE, INT, HUP, TERM, USR1, USR2, ALRM | **Partial.** Copy locally twice, compare metadata and links, then try a remote shell. ACLs, xattrs, O_NOATIME and extent-aware sparse copies are outside the ordinary path. |
| htop with ncurses | getdents64, openat/read/readlink, sysinfo, sysconf via affinity, getpriority/setpriority, kill, nanosleep, poll, TCGETS, TCSETS, TIOCGWINSZ | /proc/{stat,meminfo,loadavg,uptime,version}, /proc/PID/{stat,statm,status,comm,cmdline,exe,task}, CPU sysfs above, terminfo. No socket options | WINCH, INT, TERM, TSTP, CONT and the selected target signal | **Changed, partial.** Compare live threads, CPU, RSS and virtual size. /proc/cpuinfo, /proc/sys/kernel/pid_max, maps, smaps, io, cgroup and environment data are absent. Check the selected version's startup probes and unavailable columns. |
| Go, including pure Go | raw clone 0x50f00, optional TLS, futex PRIVATE, sigaltstack per M, tgkill, sched_getaffinity, getrandom, mmap hint and fixed commit, madvise DONTNEED/FREE/HUGEPAGE/NOHUGEPAGE, epoll ET with RDHUP, eventfd, nanosleep, prlimit64 | /proc/self/exe, /proc/self/fd, optional /proc/self/maps, cgroup and huge-page probes. net uses SO_ERROR, REUSEADDR, KEEPALIVE, TCP_NODELAY and optional keepalive tuning | URG for preemption, PROF for profiling, PIPE, SEGV, BUS, ILL, FPE, INT, TERM | **Changed, partial.** Check an admitted binary with busy goroutines, GC under allocation pressure, timers and loopback netpoll. Large metadata mappings, high hints, cgroup discovery and real preemption need guest observation. |
| Rust with musl std | pthread clone, futex WAIT/WAKE PRIVATE, sigaltstack and guard pages, mmap STACK, mprotect, getrandom, sched_getaffinity, clock_gettime, fcntl, spawn/wait. Async runtimes add eventfd and epoll ET | /proc/self/exe, optional /proc/self/maps and CPU quota files. std::net uses SO_ERROR, REUSEADDR, timeouts and TCP_NODELAY. FIONBIO for nonblocking sockets | PIPE usually ignored, SEGV, BUS, CHLD, INT | **Changed, partial.** Check current_exe, available_parallelism, guarded worker stacks, join, randomness, spawn and a socket wake. Async runtime behavior depends on the chosen backend. |

## Coverage and integration

- [Hosted program calls](../../tests/host/linux_program_calls.hpp) run through
  the [file I/O model](../../tests/host/linux_file_io_equivalence_tests.cpp)
  with all ten register and memory codecs. They cover return and refusal
  paths, clock records, entropy flags, mapping flags, clone admission,
  epoll timeout decoding, descriptor ioctls and queue lengths. The models
  use a host kernel configuration and simulated user memory.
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
  ENOSYS there.
- Boot standalone kernels and verify paired OS SDK consumption for all
  profiles and modes. Mount devfs, procfs and sysfs, provide entropy and
  a clock, and run the probe on one and multiple CPUs before the program
  workloads above. Keep guest and hardware receipts in ObfuscationEvidence.

## Exported layout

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

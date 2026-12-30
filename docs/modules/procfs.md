# Process information (procfs)

ObfuscationOS mounts `kernel_procfs` at `/proc`. Before
`ok_boot_filesystem`, the kernel attaches the callbacks in
`src/core/procfs_source.cpp`. The hosted model can supply the same
`fs::ProcSource` to `fs::ProcFileSystem`. Both native and Linux callers
use regular VFS operations. The formats follow the
[Linux procfs documentation](https://docs.kernel.org/filesystems/proc.html)
and the [proc manual](https://man7.org/linux/man-pages/man5/proc.5.html).

## Coverage and limits

| Path | Source and units |
|---|---|
| `stat` | Aggregate and per-online-CPU time, dispatch count, boot epoch when known, processes created, runnable threads and handled interrupt total |
| `meminfo` | Managed, free and unpromised memory, file cache and dirty bytes, compressed store size and original size in KiB, zero disk swap |
| `vmstat` | Free, cached, dirty and zero pages, clean evictions, anonymous scans, compressed restores and OOM kills |
| `pressure/memory` | Measured `some` stalls in the cache handoff path, with time in microseconds and percentages |
| `PID/oom_score_adj` | Signed victim adjustment in -1000..1000, inherited on fork |
| `uptime` | Monotonic time and sum of online CPU idle time, in seconds with two decimals |
| `loadavg` | One, five and fifteen minute averages, runnable/live thread counts and last published task ID |
| `interrupts` | Successful dispatches by registered vector and online CPU, with handler names |
| `net/dev` | The configured Ethernet interface, counted at the distribution frame boundary |
| `net/tcp`, `net/tcp6`, `net/udp` | Open native TCP endpoints and bound IPv4 UDP sockets, addresses in native 32-bit words, ports in hex, Linux state codes, queues, UID and inode |
| `net/unix` | Open UNIX descriptions, references, type, state, listening flag, socket inode and available local name |
| `mounts` | Attached VFS slots, escaped targets, provider types and access mode from root metadata. A covering root hides the underlying RAM root |
| `filesystems` | Built-in file and pseudo-filesystem types |
| `version`, `sys/kernel/{hostname,ostype,osrelease,version,domainname}` | Linux personality and hostname used by uname |
| `self` | Link to the reader's decimal PID |
| `PID/stat`, `PID/status` | The 52 positional fields, and named state, IDs, thread count and process memory |
| `PID/statm` | Virtual, resident, shared file, executable and writable pages. Legacy library and dirty slots are zero |
| `PID/smaps` | Every mapping as in maps, with its resident, proportional, shared, private, anonymous, compressed (as Swap) and locked KiB. A page of a file is dirty when the mapping may write it. [smaps.c](../../tests/linux/smaps.c) compares it with Linux |
| `PID/smaps_rollup` | User mapping bounds, resident KiB and zero swap, empty without user mappings |
| `PID/comm`, `PID/cmdline` | Leader name up to 15 bytes and NUL-separated arguments captured at exec, capped at 128 bytes |
| `PID/task/TID/` | Live threads, with stat, status, comm, statm and cmdline. Pid is the TID and Tgid is the PID |
| `PID/io` | Character and call counts, observed block bytes and cancelled dirty bytes |
| `PID/cwd`, `PID/exe`, `PID/root` | Recorded working directory, executed file and the single namespace root |
| `PID/fd/N`, `PID/fdinfo/N` | Descriptor link and description details. The devfs link `/dev/fd` uses `/proc/self/fd`. The links `/dev/stdin`, `/dev/stdout` and `/dev/stderr` select entries 0, 1 and 2 |
| `PID/wchan` | The single character 0 |
| `cpuinfo` | Online processor numbers and the architecture name |
| `sys/kernel/pid_max` | Exclusive task number limit |
| `sys/kernel/{shmmax,shmall,shmmni,sem,msgmax,msgmnb,msgmni}` | [System V IPC](sysv-ipc.md) limits. Shared memory uses bytes for shmmax and pages for shmall. The semaphore fields are SEMMSL, SEMMNS, SEMOPM and SEMMNI. |
| `sysvipc/{shm,sem,msg}` | Live objects, including segments awaiting last detach. Keys are signed, permissions octal and timestamps in seconds. Shared segment size is the requested byte count and RSS counts resident backing bytes once across aliases. |
| `sys/fs/mqueue/*` | [Read-only POSIX message queue limits](mqueue.md) |
| `sys/kernel/random/boot_id`, `sys/kernel/random/uuid` | Version 4 UUID from trusted random bytes, cached for the boot or fresh per read. EAGAIN without entropy |
| `sys/net/ipv6/conf/eth0/disable_ipv6` | 1 suspends IPv6 and clears learned configuration. 0 restores manual configuration and restarts DAD where required |
| `sys/net/ipv6/conf/eth0/accept_ra` | 0 stops solicitation and ignores new advertisements. Existing leases age normally. Both 1 and 2 accept advertisements on this host |
| `sys/net/ipv6/conf/eth0/use_tempaddr` | -1 or 0 removes temporary addresses, 1 enables them while preferring stable addresses, 2 prefers temporary addresses |
| `sys/vm/overcommit_memory` | Read-only 0 for ordinary admission. Quotas and backing availability still apply |
| `PID/maps` | User area ranges, permissions, private/shared mode and stack or heap markers. File offsets, devices and inode numbers are placeholders |
| `PID/limits` | Linux resource names, current and maximum values and units |
| `PID/environ`, `PID/auxv` | Initial environment range and saved binary auxiliary vector in target word order |
| `PID/mountinfo` | Mount slots with escaped paths, parent links and inferred types. Per-mount options and propagation are incomplete |

Housekeeping and system readers sample runnable user threads in five-second
periods. The first sample for a new period advances the averages once,
even when CPU 0 has spent the whole interval in user mode.
The load averages use exponential decay, applying the current sample over
missed intervals. The scheduler has no separate count of tasks in disk
wait. Kernel records for idle, drivers and modules appear as I and do not
inflate the runnable count. The live denominator includes kernel tasks.
There is no `procs_blocked` estimate or softirq classification.

`btime` subtracts monotonic time from the same realtime sample before
rounding down to seconds. A clock change can move the boot epoch.
Without a usable epoch the line is omitted. Field 22 in stat uses
monotonic creation time in 1/100 s ticks. Worker creation time is
independent of the leader's.

The memory scan counts virtual reservations. Deferred, compressed and revoked pages
are excluded from RSS. Each mapped resident frame counts in each process
that maps it. The shared column uses resident file mapping records. Text
and data use intended execute and write access, including copy-on-write
and temporarily withheld access during reference sampling.
For vfork, the reader releases the child's mm gate and checks the lender's
address-space root, slot and generation. If the loan ends between holds,
the child snapshot has zero counts. No mapping reference census is
available for PSS. No private/shared dirty split is inferred.

`net/dev` counts frames received and submissions accepted by the extension,
plus transmit errors and executor or backlog drops. These are software
counters. Driver-only losses and physical link errors are unavailable.
TCP listeners report the accept queue and UDP reports queued payload
bytes. Sockets without a live open description are outside these tables.
Fixed positional columns without separate accounting use zero, including
socket timer columns and the masked UNIX address. The interrupt and link
counters use native words and can wrap on 32-bit targets.

A mount read checks the topology generation across slots. The native
mount-info wire format is unchanged. No device source is available, so
the source column is `none`. Unclassified providers use `none defaults`.
The VFS snapshot rejects mount paths beyond its 255-byte limit.

There is no Linux block major/minor or partition registry, driver timing
snapshot, OOM selection score, audit session or cgroup hierarchy here.
The files `diskstats`, `partitions`, `softirqs`, `oom_score`, `sessionid`
and `cgroup` are absent.

## I/O and descriptors

The [seven I/O fields](https://man7.org/linux/man-pages/man5/proc_pid_io.5.html)
sum the thread records, retired slots and waited-for children. Each
thread publishes call counts and positive return bytes through a sequence
over 32-bit words. Scalar, positioned, vectored and file-copy operations
are charged at completion. Copies charge both directions. A failed
call adds no bytes. Pinned pread, pipe and TCP reads and
writes publish once at commit, including when pending work forces a return
to the scheduler. Socket sendto and recvfrom do not count as reads or writes.

Successful synchronous RAM and virtio block transfers accumulate on the
issuing CPU. Truncating dirty cache pages contributes their page size to
cancelled writes. The scheduler charges the occupied interval on
switch-out. The latest stretch can therefore lag. Cache hits and pipe
traffic do not imply disk traffic. Independent distribution drivers and
deferred writeback on another task cannot be attributed to the original
caller through this interface.

[fdinfo](https://man7.org/linux/man-pages/man5/proc_pid_fdinfo.5.html)
shows decimal position, octal target-ABI status flags including CLOEXEC,
the mount slot plus one for mounted objects and the inode where known.
There is no synthetic mount number for an anonymous object. Pipes and
sockets use their fstat inodes. Anonymous links distinguish eventfd,
epoll, signalfd, timerfd, inotify, pidfd, process jobs, child events,
module files and named memfds. Terminals use device paths.

The extra lines describe event counters and semaphore mode, signal masks,
timer clocks, unread expirations and intervals, pidfd targets, epoll
registrations and inotify watches. Inotify prints an inode only when one
came from the provider. Internal fallback keys are never rendered.
Device IDs, file handles and timer flags that are not retained are absent.

## Who may read what

Maps, smaps, environ and auxv use the private-link credential check. Exec records
the environment addresses and a copy of the auxiliary vector. Reading
environ uses the current bytes at those original addresses under the
address-space gate. Changing the libc environment pointer does not move
that range. Fork copies the vector information with the image.

The process list and ordinary process files are public. Owner IDs follow
effective credentials. The private check for links, fd, fdinfo, io and
smaps_rollup admits the same process and root. Otherwise the target must
be dumpable, and the caller's effective user and group must match all
three corresponding real, effective and saved IDs. This kernel has no
independent filesystem IDs or ptrace capabilities. Effective ID changes
clear dumpability. Fork inherits it and ordinary exec resets it.
Descriptor directories are 0500. The io and fdinfo files are 0400.
A read checks access again even for a descriptor opened earlier.
Opening a read-only attribute for writing fails with EACCES even for root.
The three eth0 IPv6 controls are root-owned 0644 files. Each write
checks effective UID 0 and accepts one decimal value at offset zero
with an optional final newline. Privacy requires a platform IID
callback or trusted entropy source. Enabling it without either returns
EOPNOTSUPP. Transient entropy failures defer generation. The controls
apply to the configured Ethernet interface only.
The owner or root may write a signed decimal value to `oom_score_adj`
at offset zero. The kernel rechecks the executable image under the task
lock before changing the value. Only root can lower the inherited floor.
A killed task's status includes its exit reason, page count and score.
Kernel addresses, register contents and wait sites are hidden. Control
characters and backslashes in task names are escaped.

Exec records the selected file independently of argv and PR_SET_NAME.
Scripts name the interpreter. Relative names use the available cwd or
directory descriptor path. The working directory is recorded at chdir
or fchdir. Open paths up to 95 bytes fit inline. Longer names can use
one object page through the last description reference. An unavailable
path can yield ENOENT or the descriptor label `(path too long)`.
These strings do not follow later renames and unlinks. Following a link
performs ordinary path resolution and cannot reopen anonymous objects.

## Nodes and ended processes

The provider caches 80 PID or TID entries and 80 descriptor entries.
A retained node binds the IDs, executable image and live or zombie
state. Descriptor nodes bind the installation token as well. A fresh
lookup can see a replacement. The frozen image remains visible during
an unpublished exec load and until exit tears down its address space.
An older descriptor fails the identity check, including between offset
reads. Exec hides the image during the
interval from replacement to command publication. The reader pins the
slot, takes the address-space gate, checks visibility under the task
table and samples thread state under the task lock. Separate reads
can observe changes in counters or scheduling state.

The provider gate protects lookup and retention. PID lookups skip the
mapping scan and system statistics. Reads can proceed outside the big
kernel lock except for the hostname, which shares its writer's lock.
A socket-table read orders the network service before the file position
and visits at most 32 description slots per table-lock hold. Reading a
position through fdinfo never takes a second position lock. The page
cache keeps per-CPU deltas so memory reports need no cache walk.

Native and Linux getdents64 return fixed names followed by ascending
PIDs. Each page holds at most 32 entries. Cookies resume above the last
returned PID, TID or fd even after removal. A sweep can cover all 1,024
process slots without pinning the whole table.

## Native shutdown enumeration

With procfs mounted, PID 1 can enumerate shutdown targets without forking or
scanning up to the highest PID ever issued.

1. Open `/proc` with `OK_SYS_OPEN` and `OK_O_RDONLY | OK_O_DIRECTORY`.
   Call `OK_SYS_GETDENTS64` (217) with the fd, a 4096-byte buffer and its
   size until it returns zero. Each positive result is a byte count. Advance
   by the native-endian uint16 length at offset 16 of each record. The
   NUL-terminated name starts at offset 19. Check both fit in the returned
   bytes. Parse only all-decimal names as positive PIDs and skip PID 1.
2. Open and read `/proc/PID/status`. Use the first letter after `State:`
   and whitespace. R, S and T are live targets, including stopped processes.
   Skip I (kernel) and Z (already exited). `PPid:` identifies direct and
   adopted children if needed. Close each file and the directory after use.
3. A sweep is not a snapshot. A listed PID can disappear before the status
   read or signal, and a fork after the last scan can escape the sweep.
   Drain wait4 separately and repeat from a fresh directory open as needed.
   Check the absolute shutdown deadline during each sweep. An enumeration
   error does not establish an empty system.

## CPU time

The scheduler charges an occupied slot to its process from
`SchedulerState::occupy_locked` to `vacate_cpu_slot`. The runtime installs
the monotonic clock with `set_accounting_clock`. The occupant, slot times
and dispatch count share a sequence over 32-bit words (`CpuTimes`).
Both endpoints take their timestamps inside the write sequence. A reader
samples the running stretch inside that sequence and retries on change.
A slice without a start timestamp contributes no time.

- `ctxt` includes dispatches on every configured CPU, even while offline.
- `PID/stat` separates user and system ticks and includes accumulated
  child times. Thread stat uses the selected thread's own counters.
- `/proc/stat` uses separate CPU counters in 1/100 s ticks. User time spans
  a backend invocation through its final trap or refusal, including any
  intermediate immediate returns. Process and thread readers settle long
  open entries and omit a short unclassified tail as described in
  [Linux CPU accounting](process-resources.md#cpu-accounting).
  Idle spans only the CPU 0 scheduler halt or
  the secondary loop's local wait, including an ongoing wait. The interrupt
  entry or the first code after a masked wait closes idle before timer,
  device or IPI service, including mapping synchronization. The wait
  return covers spurious wakes. The scheduler idle flag merely advertises
  availability. Polling, device waits inside syscalls, bottom halves,
  module work and all remaining online time count
  as system. The scheduler's fair clock still measures slot time alone.
- CPU 0 starts at boot. Secondaries accumulate online intervals across
  restarts. Each CPU has one mode (offline, system, user or idle), one
  timestamp and three totals. The owner opens a single sequence before
  sampling time and charges the old mode. A reader samples its own clock
  inside that sequence and retries on change, including across carries
  between 32-bit words. No CPU total depends on the earlier uptime sample.
  The aggregate adds the online CPUs before rounding and `/proc/uptime`
  sums the same idle intervals. Ending a process preserves CPU history.

## Tests

- `scripts/test_procfs.py` exercises the tree, I/O decoding and descriptor
  flags for all ten Linux profiles on the hosted scheduler model.
- `scripts/test_linux_process.py` exercises the kernel provider, including
  a CPU-time sample of six files each for 100 modeled processes.
- `scripts/test_page_cache.py` checks cache deltas and truncation.
- `tests/linux/proc_watch.c` cross-checks process, descriptor and system
  files and holds files over exec and reap in a Linux ABI guest.
- `scripts/test_linux_clock_set.py` checks the kernel procfs source with a
  fractional boot anchor, epoch zero, a clock setting and unavailable realtime.
- `scripts/test_native_job_control.py` exercises the kernel source with
  hosted mappings and task lock contention.
- `xmake test`: `verify_procfs` in `tests/kernel/roadmap/unix_vfs_tests.cpp`
  reads the running kernel through the provider on each profile.
- For guest coverage check the OS task manager and tools such as
  `ps`, `top`, `free` and `uptime` against the live provider.

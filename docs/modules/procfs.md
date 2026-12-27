# Process information (procfs)

`fs::ProcFileSystem` (`ok/fs/procfs.hpp`) serves the part of Linux `/proc`
that ordinary tools read: `ps`, `top`, `pidof`, `uptime` and a task manager.
Like the CPU sysfs provider (`sysfs.md`) it is a constant-initialized object
whose root the distribution mounts: `kernel_procfs`, attached before
`ok_boot_filesystem` runs. ObfuscationOS mounts it at `/proc`. The
facts come from a table of functions (`fs::ProcSource`):
`kernel_proc_source(kernel)` in the kernel (`src/core/procfs_source.cpp`), a
model in the hosted tests.

| Path below the mount | Content |
|---|---|
| `stat` | `cpu` and `cpuN` lines of the online CPUs, `ctxt`, `btime`, `processes`, `procs_running`, `procs_blocked` |
| `meminfo` | total and free memory; buffers, cache and swap are 0 |
| `uptime` | uptime, then all CPUs' idle time, in seconds |
| `loadavg` | load averages 0.00 (not kept), running/total processes, the newest PID |
| `version` | the kernel's name and release |
| `self` | a symlink to the reading process's PID |
| `PID/stat` | Linux's 52 fields |
| `PID/statm`, `PID/status` | sizes in pages; name, state, IDs, memory, threads |
| `PID/cmdline` | the arguments of the last exec with their NULs |
| `PID/comm` | the name: the last component of the executed path, 15 bytes |

The kernel's own records (idle, drivers, modules) are listed in state I,
as idle kernel threads without memory; `ps` shows their names in brackets.
Fields the kernel has no value for are zero (page faults, priorities, the
controlling terminal). `VmSize` and `VmRSS` are equal, since native mappings
are eager; a page shared after a fork counts in both processes.

`/proc/stat` reports `btime` in whole Unix seconds. The kernel samples
realtime and uptime together and subtracts uptime before rounding down.
`btime` stays constant between clock settings and can change once per setting.
It is zero if boot predates the Unix epoch or realtime is unavailable.
`/proc/uptime` still reports monotonic time without a realtime clock.
Field 22 of `PID/stat` records uptime at process creation in 1/100 s ticks
and is independent of wall-clock settings.

## Who may read what

Every file is 0444 and belongs to the process's effective user, so every user
may list all processes and read the files above, as on Linux without
`hidepid`. Ending a process is `kill`, whose own permission rules do not
change. What Linux puts behind its ptrace check does not exist here:
`environ`, `maps`, `mem`, `fd`, `exe`, `cwd` and `root` are absent, and the
code, stack and register addresses, signal masks and `wchan` in `stat` are 0.
Opening a file for writing is EACCES, for root too. A name's control
characters and backslashes are escaped, so a process cannot forge a line of
`status` through its name.

The command line is a copy the kernel makes at exec, cut at 128 bytes. A
program that changes its arguments in place is not seen, and nothing reads
another process's memory.

## Nodes and ended processes

The scheduler admits up to 1,024 processes. Directory cookies page through
their PIDs independently of the 80 cached process nodes. A lookup can
reuse an unreferenced node. A descriptor keeps its original PID even
after that process ends. A held descriptor then reads ESRCH,
and its `fstat` is ENOENT; it never shows another process. Scalar and
vectored reads pin the description and check the node even when a sibling
is retiring. They run under the kernel lock (`concurrent_io()` is false).
Path walks, `stat` and directory listings run without it. The provider's
gate (rank `fs_provider`) protects the PID a node names.

A process description pins the slot before taking `mm` for the page count,
command name and argument bytes. Exec publishes the command under the same
gate as the new image. The reader rechecks visibility under the task
table, which protects lineage.
The process's task lock protects the thread count, scheduling state and
CPU accounting. The system counts sample process creation under the
task table and take each process's task lock in turn for the running count.
Separate reads may see different values.

Native and Linux `getdents64` list the fixed names first, then PIDs in
ascending order. Each provider page holds up to 32 entries. After a PID,
the next page or call resumes strictly above the last PID returned, even
if it has since been reaped. Removing an earlier entry cannot hide a live
process. Treat the directory offset as an opaque continuation cookie.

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

The scheduler charges time, not ticks: a thread's stretch on a CPU starts
when the CPU slot is occupied and is added to its process and to the CPU when
it leaves (`SchedulerState::occupy_locked`, `vacate_cpu_slot`), read from the
clock the runtime sets once monotonic time works
(`set_accounting_clock`). Other CPUs read the occupant, times and dispatch
counts under one seqcount of 32-bit words (`CpuTimes`), since half of the
profiles lack 64-bit atomics.
A read adds the running stretch and derives idle time from the same clock
sample inside the validated sequence. Both ends of a slice take their
timestamps inside the write sequence. A reader overlapping either update
retries with the new state. A slice with no start timestamp contributes
no busy time when folded, just as while it is open.
The runtime also samples the clock
around user entry for [Linux CPU accounting](process-resources.md#cpu-accounting).

- All of it is reported as user time (`utime`, the first `cpu` column); procfs
  keeps the combined total even though getrusage separates system time. The tick is 1/100 s.
- Each CPU's idle time is its sample time minus busy time, including time
  spent offline. The aggregate in `stat` and the second field of `uptime`
  sum the online CPUs' idle samples before rounding. The first field of
  `uptime` has its own clock sample taken before collecting process data.
- `ctxt` includes dispatches on every configured CPU, even while it is
  offline. Only online CPUs contribute to the `cpu` and `cpuN` lines.
- An ended process's time stays in its CPU's total. `cutime` and `cstime`
  are 0.

## Tests

- `scripts/test_procfs.py --output DIR [--sanitize]`: the hosted model.
- `scripts/test_linux_clock_set.py` checks the kernel procfs source with a
  fractional boot anchor, epoch zero, a clock setting and unavailable realtime.
- `scripts/test_native_job_control.py` exercises the kernel source with
  hosted mappings and task lock contention.
- `xmake test`: `verify_procfs` in `tests/kernel/roadmap/unix_vfs_tests.cpp`
  reads the running kernel through the provider on each profile.
- ObfuscationOS `scripts/test_desktop_clipboard.py`: the task manager on
  the guest and, with `--procps`, BusyBox `ps`, `top`, `free`, `uptime` and
  `pidof` on it.

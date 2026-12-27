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

PIDs are not reused, so a node is bound to a PID. The provider keeps 80
process nodes (the process table holds 64); one whose process ended is given
away only when no descriptor holds it. A held descriptor then reads ESRCH,
and its `fstat` is ENOENT; it never shows another process. Reads run under
the kernel lock (`concurrent_io()` is false), so each call's text is one
moment's; two reads of one file are two moments. Path walks, `stat` and
directory listings run without the kernel lock: the process records are read
under the task table, and which PID a node names under the provider's gate
(rank `fs_provider`).

A directory read continues by position. A process that ends between two
`getdents64` calls of one listing can hide another from that listing.

## CPU time

The scheduler charges time, not ticks: a thread's stretch on a CPU starts
when the CPU slot is occupied and is added to its process and to the CPU when
it leaves (`SchedulerState::occupy_locked`, `vacate_cpu_slot`), read from the
clock the runtime sets once monotonic time works
(`set_accounting_clock`). The scheduler publishes slot time separately
under a sequence over 32-bit words (`CpuTimes`). A read adds the running
stretch. The runtime uses the same user transition timestamps for
[Linux CPU accounting](process-resources.md#cpu-accounting) and the CPU
mode counters.

- `PID/stat` still reports the combined slot time in `utime`. The process
  counters exclude the intervals between slots. `cutime` and `cstime` are zero.
- `/proc/stat` uses separate CPU counters in 1/100 s ticks. User time spans
  user entry to trap return. Idle spans only the CPU 0 scheduler halt or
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

- `scripts/test_procfs.py --output DIR [--sanitize]`: the hosted model.
- `scripts/test_linux_clock_set.py` checks the kernel procfs source with a
  fractional boot anchor, epoch zero, a clock setting and unavailable realtime.
- `xmake test`: `verify_procfs` in `tests/kernel/roadmap/unix_vfs_tests.cpp`
  reads the running kernel through the provider on each profile.
- ObfuscationOS `scripts/test_desktop_clipboard.py`: the task manager on
  the guest and, with `--procps`, BusyBox `ps`, `top`, `free`, `uptime` and
  `pidof` on it.

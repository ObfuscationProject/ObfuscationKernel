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
the kernel lock (`concurrent_io()` is false). Path walks, `stat` and
directory listings run without it. The provider's gate (rank `fs_provider`)
protects the PID a node names.

A process description pins the slot before taking `mm` for the page count.
It then rechecks visibility under the task table, which protects lineage.
The process's task lock protects the thread count, scheduling state and
CPU accounting. The system running count also takes each process's task
lock in turn. Separate reads may see different values.

A directory read continues by position. A process that ends between two
`getdents64` calls of one listing can hide another from that listing.

## CPU time

The scheduler charges time, not ticks: a thread's stretch on a CPU starts
when the CPU slot is occupied and is added to its process and to the CPU when
it leaves (`SchedulerState::occupy_locked`, `vacate_cpu_slot`), read from the
clock the runtime sets once monotonic time works
(`set_accounting_clock`). Other CPUs read a CPU's times under a seqcount of
32-bit words (`CpuTimes`), since half of the profiles lack 64-bit atomics. A read adds the running stretch. The runtime also samples the clock
around user entry for [Linux CPU accounting](process-resources.md#cpu-accounting).

- All of it is reported as user time (`utime`, the first `cpu` column); procfs
  keeps the combined total even though getrusage separates system time. The tick is 1/100 s.
- Idle time is uptime minus busy time, so time a CPU was offline counts idle.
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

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
| `cpuinfo` | Online processor numbers and the architecture name |
| `sys/kernel/pid_max` | Exclusive task number limit |
| `sys/kernel/random/boot_id`, `sys/kernel/random/uuid` | Version 4 UUID from trusted random bytes, cached for the boot or fresh per read. EAGAIN without entropy |
| `sys/vm/overcommit_memory` | Read-only 0 for ordinary admission. Quotas and backing availability still apply |
| `version` | the kernel's name and release |
| `self` | a symlink to the reading process's PID |
| `PID/fd/N` | Descriptor links, also under `self/fd` and through the devfs link `/dev/fd` |
| `PID/stat` | Linux's 52 fields |
| `PID/statm`, `PID/status` | sizes in pages; name, state, IDs, memory, threads |
| `PID/cmdline` | the arguments of the last exec with their NULs |
| `PID/comm` | The leader's current name, initially the last component of the executed path, up to 15 bytes |
| `PID/maps` | User area ranges, permissions, private/shared mode and stack or heap markers. File offsets, devices and inode numbers are placeholders |
| `PID/limits` | Linux resource names, current and maximum values and units |
| `PID/environ`, `PID/auxv` | Initial environment range and saved binary auxiliary vector in target word order |
| `PID/mountinfo` | Mount slots with escaped paths, parent links and inferred types. Per-mount options and propagation are incomplete |
| `PID/exe` | Symlink to the recorded absolute exec path, where available |
| `PID/task/TID/` | Live threads, with `stat`, `statm`, `status`, `comm` and `cmdline` |

The usual 4095-byte pathname limit includes the mount prefix. Reading
`self` copies the caller's decimal PID directly into the link buffer,
without a terminating NUL. Following it preserves the remaining path.

The kernel's own records (idle, drivers, modules) are listed in state I,
as idle kernel threads without memory; `ps` shows their names in brackets.
Fields the kernel has no value for are zero (page faults, the
controlling terminal). `VmSize` includes deferred pages and unbacked Linux
address reservations. `VmRSS` counts
resident mappings, including a shared page in each process that maps it.
For a vfork borrower the reader releases the child's mm gate before
checking the lender's root, slot and generation. If the loan ends between
holds, that read keeps the child's identity and reports zero page counts.

`/proc/stat` reports `btime` in whole Unix seconds. The kernel samples
realtime and uptime together and subtracts uptime before rounding down.
`btime` stays constant between clock settings and can change once per setting.
It is zero if boot predates the Unix epoch or realtime is unavailable.
`/proc/uptime` still reports monotonic time without a realtime clock.
Field 22 of `PID/stat` records uptime at process creation in 1/100 s ticks
and is independent of wall-clock settings.

## Who may read what

Maps, environ and auxv use the private-link credential check. Exec records
the environment addresses and a copy of the auxiliary vector. Reading
environ uses the current bytes at those original addresses under the
address-space gate. Changing the libc environment pointer does not move
that range. Fork copies the vector information with the image.

The executable link uses the descriptor access check. Exec saves the
selected file's path under the address-space gate. A script names its
interpreter. The path is independent of the arguments and of PR_SET_NAME.
Fork inherits it. A relative exec uses the available cwd or directory fd
path. An unrecorded path or ended process gives ENOENT. Like a descriptor
path this is a snapshot. Symlinks and dot components can remain in it,
and following it after rename or unlink can fail or reach a different file.

Descriptor directories are 0500. The source checks the reader against the
target IDs for other processes unless the reader is root. Listings resume
at the next descriptor number. Links show the recorded open path or a
synthetic name for anonymous files. Path strings do not track later renames
or implement Linux magic-link reopening.

Every ordinary file is 0444 and belongs to the process's effective user, so every user
may list all processes and read the files above, as on Linux without
`hidepid`. Ending a process is `kill`, whose own permission rules do not
change. What Linux puts behind its ptrace check does not exist here:
`environ`, `maps`, `mem`, `cwd` and `root` are absent, and the
code, stack and register addresses, signal masks and `wchan` in `stat` are 0.
Opening a file for writing is EACCES, for root too. A name's control
characters and backslashes are escaped, so a process cannot forge a line of
`status` through its name.

The command line is a copy the kernel makes at exec, cut at 128 bytes. A
program that changes its arguments in place is not seen, and nothing reads
another process's memory.

## Nodes and ended processes

Thread directories share the 80-entry cache with process directories.
Task listings advance by TID within one group. Each read checks both IDs
again. An exited worker's open status file cannot turn into the next
worker's. Thread stat reports the scheduler's accumulated CPU nanoseconds
in USER_HZ ticks, the last CPU, nice value and state. Status distinguishes
Pid and Tgid. Memory, command line and start time come from the group.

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

The scheduler charges an occupied slot to its process from
`SchedulerState::occupy_locked` to `vacate_cpu_slot`. The runtime installs
the monotonic clock with `set_accounting_clock`. The occupant, slot times
and dispatch count share a sequence over 32-bit words (`CpuTimes`).
Both endpoints take their timestamps inside the write sequence. A reader
samples the running stretch inside that sequence and retries on change.
A slice without a start timestamp contributes no time.

- `ctxt` includes dispatches on every configured CPU, even while offline.
- `PID/stat` still reports the combined slot time in `utime`. The process
  counters exclude the intervals between slots. `cutime` and `cstime` are zero.
- `/proc/stat` uses separate CPU counters in 1/100 s ticks. User time spans
  a backend invocation through its final trap or refusal, including any
  intermediate immediate returns. The process and thread count through
  the last successful trap, as described in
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

# Canonical process resources

`Scheduler` is the sole owner of process and thread records. `Process` and
`Thread` are compatibility aliases for `ProcessControlBlock` and
`ThreadControlBlock`. `ProcessManager` is a non-owning facade and requires an
explicit `Scheduler &`; constructing it does not create another process table.
Scheduling policy selection remains a constrained template.

Each process owns credentials, parent/child links, descriptor slots, cwd, umask,
heap/mmap metadata and an address-space description. Each thread owns its CPU
context, TLS and wait state. The native `UserFrame` belongs to the same thread;
its address-space handle and page ownership list belong to the same process.
The native runtime must release physical backing and destroy the hardware space
before reaping. Reaping a process that still owns native pages returns `busy`.

Each process keeps its first eight descriptor slots inline for early boot.
Higher numbers use 128-slot leaves allocated before taking the files lock
and published after a recheck. Leaves survive close and are returned at
resource teardown. Used, reserved and close-on-exec bitmaps let allocation,
range close and exec skip whole words. Lowering NOFILE affects new numbers
only. The ceiling stays at 64. Hosted models can compile all translation
units with `-DOK_HOSTED_MAX_PROCESS_FDS=1024` to exercise the wider table.

Fork prepares private leaves, then takes one snapshot under the files and
open-description locks. It increments each installed reference as it copies
the slot. On overflow it reverses the completed increments while the parent
still holds those references. Pending installations stay with the parent.

Descriptor slots hold a stable pointer and ID in the scheduler's open-file-description pool.
A bootstrap page holds stdio. Further groups of eight descriptions and their
position locks use native object frames, returned when the last slot retires.
Of 4096 slots, 64 are reserved for system callers. Their pages are always resident:
a system caller that finds no frame for an ordinary page takes a reserved slot, so
ordinary users who hold every object frame cannot refuse it one. Each class has a
free list.
UNIX rights tracing keeps marks and a worklist on the description pages. A provider index checks
exclusive TCP and shared-file ownership under `ofd_table`.
`fork` and `dup` retain those descriptions, sharing offsets and status flags while
keeping descriptor flags and tables independent. Each description has a
position lock (rank `ofd_position`) held across each offset-dependent read
or write slice, seek and directory read together with its provider call, and around
`F_SETFL` to serialize append changes. `DescriptionFlags` holds one atomic
word shared by all aliases. `F_GETFL` takes one snapshot. `FIONBIO` and
`F_SETFL` update only their mutable bits. Staged reads of nodes and memfds hold
a sleeping position claim across all slices and advance the offset only
for chunks copied to the caller. Exec waits for admitted file requests
and thaws the group so they can finish. New requests retain their target
and decoded arguments before waiting for admission. For a missing
`O_CREAT | O_TRUNC` target, the request retains the path and its starting
directory and postpones creation and descriptor publication. A failed exec lets
them resume. A successful exec releases them with the old image.
Close or replacement can remove a descriptor slot while the transfer
finishes on the original open description.
The last reference releases it. [Locking](locking.md) describes how
writes also serialize across independent opens.
`exec` closes only CLOEXEC descriptors and preserves cwd/identity.
For native exec the thread that claimed the group closes them after retiring
the old image's robust lists and clear-TID words. A file release callback can
therefore observe the completed updates even if entry-stack release later fails.
Standalone scheduler replacement closes the descriptors itself.
Legacy descriptor-table metadata helpers reject copying or closing live
descriptions; those operations must go through the scheduler to maintain counts.
ELF/map validation completes before any existing image is replaced. Exit records
one status and releases descriptors once; wait consumes the zombie once.
Normal exit codes and termination signals are stored separately. `wait_status()`
encodes the low eight bits of a normal exit code, including negative input, or
the terminating signal without interpreting a negative exit as a signal.

Exit immediately reparents children to the kernel service reaper (parent zero).
Live orphans continue running. At native-loop service boundaries,
`reap_orphans()` removes exited parent-zero processes after their native backing
has been released. It never consumes children whose parent is still alive, and
it runs outside dispatch while no PCB/TCB pointers will be reused after removal.
This bounded policy reports `getppid() == 0` for orphans; it does not implement
init adoption or subreapers.

`PosixService::activate(pid)` selects the executing resource context;
`activate(0)` returns to kernel services. The runtime uses `fork`, `exec`, `exit`
and `wait` on that same service. Kernel diagnostics explicitly use context zero
so a shell identity switch cannot rewrite the scheduler's last selected daemon.
GUI input, extension callbacks and post-scheduling refresh use the same service
context. The native loop also returns to it when no native task is runnable;
current native bridges pin their process to CPU 0 until AP execution exists.

Pipes use bounded shared buffers. Empty reads block while writers exist and
return EOF after the last writer closes; full writes block, and writes with no
reader return `broken_pipe`. Read/write/close wake the matching blocked threads.
Wait blocks the caller until child exit. A native runtime retries the saved
syscall once its canonical thread becomes runnable; it does not allocate a
second waiting-task table.

Host regressions exercise ownership identity, resource separation, shared
open-file offsets, descriptor retention, exec rollback, CLOEXEC, single reaping,
pipe EOF and wakeup, repeated orphan reaping, exit/signal status and malformed ELF
rejection:

```sh
python3 scripts/test_process_resources.py
python3 scripts/test_static_dispatch.py
python3 scripts/test_archive.py
python3 scripts/test_kernel_services.py
```

The first two retain all ten architecture profiles. These are model and host
checks; native execution acceptance is performed separately in QEMU. Large
scheduler model fixtures use static storage instead of consuming the 1 MiB
bootstrap stack.
The service regression invokes real GUI callback boundaries with a host native
execution stub and verifies that selected or blocked process identities survive.

## Resource limits

`ProcessResources::limits` holds the process's own soft and hard values:
`RLIMIT_AS` and `RLIMIT_DATA` in bytes (default unlimited), `RLIMIT_STACK`
(8 MiB soft, no maximum) and `RLIMIT_NOFILE` (64, the size of the descriptor
table, which no request may exceed). Fork copies them and exec keeps them.

A new descriptor takes a number below the soft open-file limit, whichever call
makes it: open, pipe, socket, accept, `SCM_RIGHTS`, `dup2`, `fcntl(F_DUPFD)`.
It is the lowest free number, 0 to 2 included. Lowering the limit closes
nothing, and what needs no new number still works at it: `dup2` of a descriptor
to itself, `truncate` of a path. Linux `poll` takes at most as many records as
the soft limit. Native mappings are eager, so the process's
charge is its mapped user page count: `native_mmap` (and therefore brk), growth
of the main stack, and the replacement image at exec, are admitted only while
the result fits the soft address-space limit and the backend's per-space mapping
capacity. brk growth
must also stay within the data limit. A failed admission returns `ENOMEM` and
leaves the existing mappings unchanged. Lowering a soft limit below current
usage is allowed; only later growth fails.

The main stack starts with the 16 pages exec gives it and grows down when a
thread, or a kernel copy for one, touches an address below it. One step adds 16
pages, or only what the touch needs where a limit has no room for more. The stack may reach `RLIMIT_STACK` below its end, and at most an
eighth of the user window (`stack_floor`); 256 pages (`stack_gap`) stay free
between it and the next mapping below. `mmap` without an address and the
program break stay out of that room; an address `mmap` may choose to ignore is
taken unless it lies in the stack or that gap. A touch the stack cannot grow to is the
ordinary fault (`SIGSEGV`, or `EFAULT` from a system call), and so is one below
a stack whose lowest page lost its access. The stack never shrinks. Stacks a
program maps for its own threads do not grow. As on Linux, exec takes argument
and environment strings with their pointers up to a quarter of the soft stack
limit, 128 KiB at least and 256 KiB of strings at most (`E2BIG`).

Native `getrlimit` and `prlimit64` (pid 0 or the caller) read and set the four
resources with the common UAPI numbers (`RLIMIT_DATA` 2, `RLIMIT_STACK` 3,
`RLIMIT_NOFILE` 7, `RLIMIT_AS` 9) and the `ok_rlimit` layout. A soft value above
its maximum is `EINVAL`; raising a maximum requires effective UID 0 (`EPERM`).
Other resources keep the static service values and remain read-only.

Linux-personality processes have `prlimit64`, `getrlimit`, `ugetrlimit` and
`setrlimit` on every profile that has the call, over the same limits and rules
(`include/ok/abi/linux_rlimit.hpp`: MIPS numbers 5 to 9 differently; the 32-bit
profiles keep a limit in 32 bits, name unlimited `0xffffffff`, or `0x7fffffff`
on MIPS, and their old `getrlimit` saturates at `0x7fffffff`). Resources nothing enforces read as unlimited, or as 0 for
`RLIMIT_CORE`, `RLIMIT_NICE` and `RLIMIT_RTPRIO`; a request may keep the soft
value and gets `EINVAL` for another one, so no program is told of a bound that
does not exist. The pid of `prlimit64` is 0, the caller's, or
one of its threads'; another process's is `ESRCH`.

## CPU accounting

Linux getrusage selects the process, the calling thread or reaped children.
The process keeps the time of threads that have exited. Successful reap adds
the child's own time and its reaped descendants once. Wait4 and the RV32
waitid path can copy that usage to a target rusage. A WNOHANG call without a
report leaves the usage buffer alone. The record contains two timevals in
target longs. Non-CPU fields are zero. Times reports user and system ticks
for self and children at 100 Hz and returns monotonic elapsed ticks.

CLOCK_PROCESS_CPUTIME_ID and CLOCK_THREAD_CPUTIME_ID read total CPU time
in the caller's timespec layout. The [scheduler](scheduler.md) measures
CPU residency and tracks user entry separately. Parked time is excluded.
A process clock includes the last slice of an exiting thread until the
scheduler adds it to the process total. On exec the executing thread keeps
its own CPU time, including when it takes the leader's identity. The process
keeps the work of all its threads.
The hosted model advances an injected clock through real scheduler switches.
Trap timing and concurrent CPU readings need guest checks.

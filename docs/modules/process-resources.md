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

Fork copies the ordered memory areas with the scheduler snapshot. The native
copy takes the parent's `mm` gate and refreshes that snapshot if the translation
sequence changed, for example during sibling stack growth. The areas describe
intended permissions even while copy-on-write withholds write access.
Private zero and image reservations pass to the child with their own
quota charge. With [memory pressure](memory-pressure.md) enabled, fork
retains packed records until private restore and clears child memory
locks. The OOM adjustment and privileged floor survive fork and exec. A
shared anonymous reservation acquires its common backing before normal
fork. Each batch of up to 64 resident private frames uses one pool hold
and one allocator hold to validate exact tokens and take references.

Linux vfork and the shared-VM spawn clone borrow the live root and VM
directory when the reversible exec claim can freeze the lender immediately.
With a running sibling the call first tries an ordinary fork snapshot
under the parent's mm gate. If the copy runs out of memory or encounters
a deferred shared anonymous page, the kernel rolls back the embryo and
retries once as a borrower. It freezes the group before kicking siblings
so a preempted sibling cannot run again during the wait. The caller drops
the kernel and signal locks and serves interrupts for up to 50 ms, with
an iteration bound for a stopped clock. After retaking the locks the
caller checks again for a decided stop or a queued default stop. A stop
thaws the group and discards the unpublished child, leaving the call
incomplete. The retry retains the child stack, clone attributes and the
reserved pidfd. The successful attempt installs the child's TID addresses
and publishes the pidfd to the parent.

A successful loan leaves untouched shared mappings cold. A timeout
thaws the group. If a shortage forced the retry, it returns EAGAIN.
If the retry was to avoid populating shared pages, the caller makes
one final copy with common backing for those pages. That copy can still
fail with ENOMEM.

A copied vfork child parks only its caller and has a separate address
space. Writes to private memory, including a stack variable used by a C
library to report an exec error, are invisible to the parent. A spawn
wrapper relying on that variable can return success even when exec failed.
Use a close-on-exec error pipe or an explicitly shared mapping if the
parent needs the child's error. Ordinary MAP_SHARED semantics still apply.

Descriptors and signal state belong to the child in either case. Failed
exec keeps the wait. Committed exec, exit and publication rollback release
it. A borrower clears its handle before thawing the group and never retires
the lender's frames, aliases or tables.

Procfs snapshots the child before taking the lender's mm gate separately.
If the loan ends or the generation changes between holds, the child
remains visible in that snapshot with both page counts zero.

The scheduler allocates one process block before publishing the PID.
The block holds the recorded executable and working directory for procfs,
each bounded by the pathname limit. A thread owns its I/O counters.
Retiring or reusing its slot folds those counters into the process under
the task lock. Wait also folds a reaped child's totals into the parent.
See [procfs accounting](procfs.md#io-and-descriptors) for the scope of
device bytes.
The kernel binds native signal actions, owed signals, timers, file requests
and record lock waits to this run. The last pin returns it after reap.
During nonleader exec the caller's pending signals move to the retained
leader before release of the old lease. Child lineage is rebound after
installation, once a replacement leader can receive notifications.
The rescue task manager samples CPU use for up to 64 processes per view.
Standalone hosted fixtures can supply their own flat runtime tables.

Parent lists use a shared pool with room for both sides of adoption. The
scheduler validates child identities and duplicate links before changing
parents. The native group-signal results use 32-bit counters.

Fixed address-space registries acquire stable pages as slots fill. A free
list supplies vacant entries and an active list drives visits. Idle shutdown
returns those pages. Retirement records grow in charged batches before
process publication and stay available for retries. A shrink walks registered
SHM owners, keeping each rollback directory in its reserved record. No array
of per-process rollback records is needed on the kernel stack.

Each process keeps its first eight descriptor slots inline for early boot.
Higher numbers use 128-slot leaves allocated before taking the files lock
and published after a recheck. Leaves survive close and are returned at
resource teardown. Used, reserved and close-on-exec bitmaps let allocation,
range close and exec skip whole words. Lowering NOFILE affects new numbers
only. The ceiling is 1024. A hosted build may set
`OK_HOSTED_MAX_PROCESS_FDS` to a value from 64 through 1024 in all units.

Descriptor slots hold a stable pointer and ID in the scheduler's open-file-description pool.
Two bootstrap pages cover slots 0 through 7, including stdio. Each additional native object frame holds
four descriptions, their position locks and their [inotify](inotify.md)
parent and basename records and the reverse epoll links. The last slot to retire returns the frame.
An open description records the inode and an inline path for diagnostics.
A path longer than 95 bytes can use one additional object frame until the
last reference goes away. Failure to obtain it leaves the open usable.
The network procfs files enter the network service before the description
position lock. A reader of fdinfo observes the shared offset with a single
word load so it can inspect its own descriptor without a nested lock.
An open holds the files lock and `ofd_table` together while reserving the
descriptor number, issuing its installation token and claiming the description
with its initial pin. It prepares the basename in its private slot.
RAM opens transfer the lookup reference. Ordinary opens finish the file
during the validation for publication. A FIFO or deferred truncation
needs the finished record earlier.
Other providers retain their fallible path cleanup. Publication orders
truncation and open notices before the descriptor becomes visible. A
sole RAM reference with no watches or locks can retire in the slot removal
pass. It publishes the close notice before reuse and releases the node
after dropping the table locks.
Of 4096 slots, 64 are reserved for system callers. Their pages are always resident:
a system caller that finds no frame for an ordinary page takes a reserved slot, so
ordinary users who hold every object frame cannot refuse it one. Each class has a
free list.
UNIX rights tracing keeps marks and a worklist on the description pages. A provider index checks
exclusive TCP and shared-file ownership under `ofd_table`.
`fork` and `dup` retain those descriptions, sharing offsets and status flags while
keeping descriptor flags and tables independent. Public slot views are
read-only. Under the files lock, `assign` updates the slot, count and
bitmaps together. `F_SETFD` changes only the descriptor flag. The exec
bitmap also selects every [child event descriptor](#native-child-events)
and [job control descriptor](process-jobs.md) regardless of that flag.

Fork uses the parent's open-slot bitmap to locate descriptor leaves for the
hidden child. It skips inline slots and jumps past each leaf the child already
has. It allocates outside the locks and rechecks under the parent's files
lock. A leaf containing only reservations or these process-local descriptors
needs no allocation. With the files and
open-description locks held together, fork walks installed slots in order,
checks each ID against its pointer and takes one reference per inherited
slot. It skips process-local descriptors and leaves unpublished numbers free
in the child. Job membership itself passes to the child at publication and
lasts until exit. A prepared descriptor operation or UNIX receive makes fork
return busy.

A stale description or reference overflow reverses the increments under
the same locks while the parent still holds each reference. Failed setup
returns private leaves before freeing the slot. If native construction or
publication fails later, the builder drains the embryo's descriptors and
retained cwd before freeing its hidden slot.

Each description has a position lock (rank `ofd_position`) held across each
offset-dependent read or write slice, seek and directory read together with
its provider call, and around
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
`exec` closes CLOEXEC and child event descriptors and preserves cwd/identity.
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

The adoption commit indexes init's child links by process slot in one
pass. A missing or repeated link or a repeated adoption entry fails the
batch before any lineage changes.

On user process exit the live designated user PID 1 adopts both live and
already exited user children before the exit wake, and receives wake-ups for
any pending child reports. They become waitable by PID 1 under the same rules
as its own children. Other orphans go to the kernel service reaper (parent
zero). Live orphans continue running. At native-loop service boundaries,
`reap_orphans()` removes exited parent-zero processes other than init once
their native backing has been released. It runs outside dispatch so no PCB or
TCB pointers survive removal. See
[init adoption](../qualification/NATIVE_INIT_ADOPTION.md).

`PosixService::activate(pid)` selects the executing resource context;
`activate(0)` returns to kernel services. The runtime uses `fork`, `exec`, `exit`
and `wait` on that same service. Kernel diagnostics explicitly use context zero
so a shell identity switch cannot rewrite the scheduler's last selected daemon.
GUI input, extension callbacks and post-scheduling refresh use the same service
context. The native loop also returns to it when no native task is runnable.

Pipes use bounded shared buffers. Empty reads block while writers exist and
return EOF after the last writer closes; full writes block, and writes with no
reader return `broken_pipe`. Read/write/close wake the matching blocked threads.
A blocking child wait saves its request and rechecks eligibility on wake.

## Native child events

On all ten profiles, native `OK_SYS_CHILD_EVENTS` (1036, introduced in UAPI 0.23.0,
`ok/uapi/syscall.h`) takes six zero words and returns a nonnegative fd.
Nonzero arguments give EINVAL. Linux callers have no such operation (ENOSYS).
Creation uses one ordinary descriptor slot and one open description, with
EMFILE and ENFILE for the respective limits. It works before the first fork.

Request `OK_POLLIN` with `OK_SYS_POLL`. The bit is set exactly when the
calling process's `OK_SYS_WAIT4(-1, 0, OK_WNOHANG, 0)` would return a positive
PID. Zero and ECHILD both mean quiet. Normal and signal exits count.
Stops and continues require separate wait options and never count here.
Neither a writable bit nor a hangup reports child state. A read with a valid
buffer fails with EINVAL. Polling never collects a status or reserves it for
a thread. Drain with nonblocking wait4 until zero or ECHILD, allowing for a
competing collector. Native parents receive no SIGCHLD. See
`ok/uapi/job_control.h` for the wait flags.

Threads share the process's descriptor table. Separate opens and duplicates
observe the same level. Each ready poll entry counts once. The immediate
backend reads a sole caller's stable slots directly, with no temporary
pin or files lock. The ordinary first poll probe
holds descriptor references in local storage. An
[epoll wait](desktop-abi.md#epoll_wait) holds only its instance and checks
each registration against its ticket. A ready result
or immediate timeout publishes no wait, consumes no ticket generation and
needs no poll object. Wide poll requests may need scratch pages.
A blocking call moves the probe into an owned object before linking and
rechecking. Select masks and TCP transfer storage are initialized only for
calls that use them. Closing one descriptor leaves
the others intact. An armed poll pins its original descriptions across close
and fd reuse. Polling an epoll descriptor also takes the kernel lock before
probing its registrations, which can include a child event source.
Fork omits all copies. A UNIX `sendmsg` that includes one in
`SCM_RIGHTS` fails with EINVAL before queuing any data or rights. Successful
exec closes all copies even if dup or F_SETFD cleared CLOEXEC.
Owner teardown cancels pending polls and drops their pins and descriptors.

The native poll path retries under the kernel lock before reading the child
list. Creation, exit, adoption, collection and poll resumption also run under
that lock. The poll links the existing any-child channel (child, key 0) once
and probes again before parking. Exit needs no new allocation, scan or wake.
The ordinary ticket admits only one completion across an exit, another fd
and a deadline. On resumption poll samples all entries again. An unrelated
exit, a job-control wake or a competing reap can leave none ready. Poll then
rearms against the original monotonic deadline. Zero milliseconds probes
once, a negative timeout waits indefinitely, and expiry returns zero if
nothing is ready.

The any-child channel uses the caller's own links. Wide polls can also
use shared entries and charged overflow pages. Nested channel collection
uses temporary charged pages for both blocking waits and immediate edge
checks. Failure to allocate a poll object, scratch page or link page
returns ENOMEM without consuming a child status. Only sources without a
channel need periodic readiness checks.
Use [procfs](procfs.md#native-shutdown-enumeration) for live shutdown targets.

## Hosted coverage

Host regressions exercise ownership identity, resource separation, shared
open-file offsets, descriptor retention, exec rollback, CLOEXEC, single reaping,
pipe EOF and wakeup, repeated orphan reaping, exit/signal status and malformed ELF
rejection:

```sh
python3 scripts/test_native_poll.py
python3 scripts/test_process_resources.py
python3 scripts/test_static_dispatch.py
python3 scripts/test_archive.py
python3 scripts/test_kernel_services.py
```

The process resource and static dispatch runners support all ten profiles.
Native poll uses a hosted x86_64 backend. Native execution acceptance runs
separately in QEMU. Large
scheduler model fixtures use static storage instead of consuming the 1 MiB
bootstrap stack.
The service regression invokes real GUI callback boundaries with a host native
execution stub and verifies that selected or blocked process identities survive.

## Resource limits

`ProcessResources::limits` holds the process's own soft and hard values:
`RLIMIT_AS` and `RLIMIT_DATA` in bytes (default unlimited), `RLIMIT_STACK`
(8 MiB soft, no maximum), `RLIMIT_NPROC` (default unlimited) and `RLIMIT_NOFILE` (1024, the size of the descriptor
table, which no request may exceed). Fork copies them and exec keeps them.

Fork and thread creation count tasks of the real UID, including staged
children and unreaped process leaders. An addition above the soft limit
returns `EAGAIN`. Zero is a limit. Real UID zero is exempt. A Linux change
of real UID succeeds even above the limit and marks the process for a
second check at execve or execveat. If still above it, exec returns
`EAGAIN` before replacing the image. Returning within the limit at exec
or successfully creating a child clears the mark. Lowering the limit alone
does not mark a process. See [execve(2)](https://man7.org/linux/man-pages/man2/execve.2.html).

The global table has 4096 open file descriptions, including 64 system slots. Each nonzero effective
UID can hold at most 2048. A claim at that ceiling returns `EMFILE`.
The charge follows the creator until the last reference or reservation
goes away. Duplicates, forked slots and transferred references share the
original charge. A credential change does not transfer it.

A new descriptor takes a number below the soft open-file limit, whichever call
makes it: open, pipe, socket, accept, `SCM_RIGHTS`, `dup2`, `fcntl(F_DUPFD)`.
It is the lowest free number, 0 to 2 included. Lowering the limit closes
nothing, and what needs no new number still works at it: `dup2` of a descriptor
to itself, `truncate` of a path. Linux `poll` takes at most as many records as
the soft limit. The charge includes reserved and resident user pages.
`native_mmap` (and therefore brk), growth
of the main stack, and the replacement image at exec, are admitted only while
the result fits the soft address-space limit and the backend's per-space mapping
capacity. brk growth
must also stay within the data limit. A failed admission returns `ENOMEM` and
leaves the existing mappings unchanged. Lowering a soft limit below current
usage is allowed; only later growth fails.

Exec reserves at least 16 pages for the main stack. It populates enough for
the initial arguments, path, auxiliary vector and one working page. The
remaining pages start cold. The stack grows down when a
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

Native `getrlimit` and `prlimit64` (pid 0 or the caller) read and set the five
resources with the common UAPI numbers (`RLIMIT_DATA` 2, `RLIMIT_STACK` 3,
`RLIMIT_NPROC` 6, `RLIMIT_NOFILE` 7, `RLIMIT_AS` 9) and the `ok_rlimit` layout. A soft value above
its maximum is `EINVAL`; raising a maximum requires effective UID 0 (`EPERM`).
Other resources keep the static service values and remain read-only.

Linux-personality processes have `prlimit64`, `getrlimit`, `ugetrlimit` and
`setrlimit` on every profile that has the call, over the same limits and rules
(`include/ok/abi/linux_rlimit.hpp`: MIPS numbers 5 to 9 differently; the 32-bit
profiles keep a limit in 32 bits, name unlimited `0xffffffff`, or `0x7fffffff`
on MIPS, and their old `getrlimit` saturates at `0x7fffffff`). The other Linux resource pairs retain their
values across fork and exec. They default to unlimited except for a
zero core soft limit, zero NICE and RTPRIO pairs and 819,200 bytes
for each MSGQUEUE limit. Linux also enforces
[MEMLOCK](memory.md#memory-locking) and
[MSGQUEUE](mqueue.md#bounds-and-lifetime). Linux prlimit64 accepts zero or a
live TID. A foreign group requires matching real, effective and saved IDs
against the caller's real IDs, or effective UID 0. Denial gives EPERM and
an unknown target gives ESRCH.

Linux RLIMIT_CPU uses whole seconds of aggregate process residency. Fork
copies the limits and starts a new budget. Exec keeps the consumed time.
The soft threshold generates SIGXCPU (SI_KERNEL), then advances internally
to the next whole CPU second. The configured soft value remains visible
to getrlimit. A reached hard threshold takes precedence and requests
group exit by SIGKILL even with blocked signals or a full queue. Values
beyond the nanosecond counter's range act as unlimited. Changing the limit
posts work to running owners and requests a review if it is already due.

Linux PR_SET_PDEATHSIG and PR_GET_PDEATHSIG use the calling thread's
setting. The child remembers which parent thread created it. Exit of that
thread queues the selected signal to the child before adoption. Fork starts
with the setting cleared. An ordinary exec keeps the caller's setting and
an effective UID or GID change clears it. Exec retires robust lists and
clears the old clear-child-TID registration before installing new TLS.

## CPU accounting

Linux getrusage selects the process, the calling thread or reaped children.
The process keeps the time of threads that have exited. Successful reap adds
the child's own time and its reaped descendants once. Linux wait4 and waitid can copy that usage to a target rusage. A WNOHANG call without a
report leaves the usage buffer alone. The record contains two timevals in
target longs. Non-CPU fields are zero. Times reports user and system ticks
for self and children at 100 Hz and returns monotonic elapsed ticks.

CLOCK_PROCESS_CPUTIME_ID and CLOCK_THREAD_CPUTIME_ID read total CPU time
in the caller's timespec layout. The [scheduler](scheduler.md) measures
CPU residency and tracks user entry separately. Total process CPU time
includes live residency. VIRT clock samples include an open backend
interval provisionally. For getrusage, times and procfs, a reader under
the task lock commits an open user interval once it reaches 100 ms and
moves its start forward. Shorter unclassified tails wait for a later read
or a trap. A returned trap commits the remaining user time. A refused entry
charges the thread only through the last successful immediate trap, if any.
The rest counts as system time. The interval includes entry and immediate
return work. Ordinary dispatch and task-lock waits stay outside it. Parked time is excluded.
A process clock includes the last slice of an exiting thread until the
scheduler adds it to the process total. On exec the executing thread keeps
its own CPU time, including when it takes the leader's identity. The process
keeps the work of all its threads.
The hosted model advances an injected clock through real scheduler switches.
Trap timing and concurrent CPU readings need guest checks.

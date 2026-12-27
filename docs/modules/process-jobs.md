# Native process jobs

A job owns the lifetime of the process trees launched through one control
descriptor. Login policy stays in the session service. A job is independent
of the POSIX session, process group, credentials and controlling terminal.
The creator remains outside the new job.

## Interface

The C header is `ok/uapi/syscall.h`. All ten native profiles use six words,
zero in every unused argument. Errors are negative errno values. The Linux
personality has no operation for these numbers and receives no job descriptor
on fork or exec.

| Call | Arguments in order | Success |
| --- | --- | --- |
| `OK_SYS_JOB_CREATE` (1037) | `flags` equal to zero or `OK_JOB_KILL_ON_CLOSE` (1) | A nonnegative, process-local CLOEXEC fd |
| `OK_SYS_JOB_FORK` (1038) | `fd` | Child PID in the caller, zero in the new member |
| `OK_SYS_JOB_SIGNAL` (1039) | `fd, native_signal` | Zero after accepting the broadcast |
| `OK_SYS_JOB_QUERY` (1040) | `fd, struct ok_job_info *out, sizeof(*out)` | Zero after copying the snapshot |

The eight-byte record contains two native-endian `uint32_t` fields in order.
`live` counts processes including descendants in nested jobs. A stopped or
exiting process counts until zombie publication. A zombie never counts,
regardless of when its parent collects it. `flags` combines
`OK_JOB_KILL_ON_CLOSE` (1), `OK_JOB_SEALED` (2, this job accepted SIGKILL)
and `OK_JOB_SENDING` (4, recipients still await dispatch). A clear sending
bit says nothing about whether handlers have run or exits have completed.

Request `OK_POLLIN` on the job fd with `OK_SYS_POLL`. It is level-triggered
while empty, including before the first launch. It does not consume a
status. Only the controller can add a new root after the count reaches
zero. A sealed job stays sealed even when empty. Continue collecting direct
children with `OK_SYS_WAIT4`. A launch needs its own application readiness
handshake. A fork result alone establishes membership.

A broadcast snapshots live members. Standard native signals 1 through 31
are accepted except 16 (no MIPS Linux counterpart) and the terminal stops
20 through 22 (which require POSIX orphan-group checks). Use `OK_SIGSTOP`
and `OK_SIGCONT` for job-wide stops and resumes. Generation uses kernel
sender semantics, normal dispositions and recipient numbering. A concurrent
ordinary broadcast can return EBUSY until dispatch finishes. A later fork
inherits membership but no earlier ordinary signal. SIGKILL always supersedes
pending dispatch, closes admission throughout the subtree and is idempotent.
It cannot be caught or blocked. Wait for zero live members before cleanup.

Wrong descriptors give EBADF. Invalid flags, reserved words, signal numbers
or record sizes give EINVAL. Bad output memory gives EFAULT. A sealed
ancestor refuses publication with EACCES. Creation can return EMFILE,
ENFILE or EAGAIN (job table or nesting limit). Normal fork resource errors
also apply. A failed launch publishes neither child nor membership. If poll
cannot allocate a wait, retain the fd and retry or query the count directly.

## Ownership and synchronization

The creator's threads share control. Duplication within its files table is
allowed. Fork omits every alias. Exec closes every alias even after dup or
F_SETFD cleared CLOEXEC. UNIX rights transfer rejects the entire message
with EINVAL. Credentials and SID never confer control. A creator inside a
job can launch only into that job or a job directly nested under it. The
child belongs to every enclosing job. A thread clone shares its process's
membership. No operation removes a live member. A change of image, thread
leader, parent, SID, PGID, credentials or stop state leaves membership
intact. The kernel currently has no ptrace implementation.

The scheduler holds 512 job slots with a maximum depth of eight. Each
contains two 1,024-bit process-slot maps with nonempty-word summaries.
The PCB holds the innermost job index. Fork checks the chain and publishes
membership under the task table lock, after all fallible setup and before
the child becomes visible or runnable. SIGKILL seals and snapshots under
that same lock. A racing publication either contributes its bit or rolls
back. A dying member clears its bits in both maps before slot reuse. The
empty transition wakes a dedicated poll channel for each affected job.
The wait links first and rechecks readiness before parking.

The last installed alias is detected under the files lock, including on
dup replacement, range close, exec and process teardown. With kill on close
this posts the same sealed snapshot without allocating. A retained poll pin
keeps the original job addressable for readiness across fd reuse but cannot
postpone the kill or recreate a controller. Without the option, the last
close leaves the members running. The slot returns to the pool when the
description and all live members are gone.

The native calls run under the kernel lock and signal gate. Files and open
description locks precede the task table. Signal delivery takes a PID from
the pending job map under the task table and releases it before operating
on the target. Housekeeping rotates among ready jobs and handles at most
eight targets per pass. Pending work keeps the runtime out of idle and a
post wakes CPU 0. SIGKILL uses the existing group-exit request and CPU kick,
including for parked and stopped groups. The next eligible pick completes
the exit. No job operation enumerates unrelated processes. Outside a job,
fork and exit take no extra job lock or allocation.

## Coverage

`scripts/test_process_jobs.py` runs slot pressure, snapshots, nesting,
randomized scheduler transitions and host-thread publication races. It
also checks the count after each exit in a job of 1,000 stopped processes.
The native job-control and poll fixtures exercise dispatch, Linux vfork,
rollback, stops, exit, close and the poll check/link race. The debug
process roadmap checks membership and retirement. These are model checks.
Guest qualification must exercise the actual trap, return, IPI, user copy,
exec and descriptor paths, including abrupt controller death and large
stopped jobs. Measure masked time and fork/exit overhead on the target.

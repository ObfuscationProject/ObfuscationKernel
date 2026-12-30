# Native process jobs

A job owns the lifetime of the process trees launched through one control
descriptor. Login policy stays in the session service. A job is independent
of the POSIX session, process group, credentials and controlling terminal.
Only a native process outside any job with a system effective UID
(`is_system_uid`, currently below 1000) can create one. The creator stays
outside. A process belongs to at most one job.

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
`live` counts processes including all descendants. A stopped or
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

A broadcast snapshots live members. Only `OK_SIGHUP`, `OK_SIGTERM` and
`OK_SIGKILL` are valid. For example, STOP and CONT return EINVAL. POSIX
job control remains separate. Without the signal runtime only KILL is
available (HUP and TERM return EOPNOTSUPP).

The descriptor authorizes HUP and TERM across credential and SID changes.
They use native kill's translation and dispositions. A Linux handler sees
its own signal frame with SI_USER and the controller's PID and real UID
at posting. A caught signal can stay pending in the shared queue through
an uninterruptible wait. An accepted asynchronous broadcast cannot return
a later per-recipient refusal to the caller.

A concurrent HUP or TERM returns EBUSY until dispatch finishes. A later
fork inherits membership but no earlier ordinary signal. SIGKILL always
supersedes pending dispatch, seals the job and is idempotent. It cannot
be caught or blocked. Wait for zero live members before cleanup.

Wrong descriptors give EBADF. Invalid flags, reserved words, signal numbers
or record sizes give EINVAL. Bad output memory gives EFAULT. Creation by a
member or ordinary account and publication into a sealed job fail with
EACCES. Creation can return EMFILE, ENFILE or EAGAIN (job table full).
Normal fork resource errors also apply. A failed launch publishes neither
child nor membership. If poll cannot allocate a wait, retain the fd and
retry or query the count directly.

## Session service

Keep the controller in the system service. Create separate kill-on-close
jobs for the greeter and the login, so locking can overlap the session.
Use JOB_FORK for each root, including provisional launches. Keep
authentication workers and the compositor outside both jobs. The child
still sets up signals, SID, credentials, environment and readiness. A
stable session leader can restart the shell inside the same job.

For these launches the service can drop the guard process and PID and SID
scans for teardown. Keep seat policy and tracking of already-running
console leaders separate. Poll the job fds alongside child events and
reap direct children. Close the compositor session first, send TERM,
allow a grace period, then send KILL to seal and confirm empty before
removing the runtime directory. Apply the same seal and empty check on
rollback. Last close on a service crash posts an asynchronous kill. A
replacement service cannot recover the old fd or assume cleanup finished.

## Ownership and synchronization

Start at `dispatch` and `service_job_signals` in
`src/user/runtime/entry.cpp`. The job table and signal budget are in
`include/ok/sched/process_jobs.hpp`. Follow `src/sched/scheduler.cpp`
for membership changes.

The creator's threads share control. Duplication within its files table is
allowed. Fork omits every alias. Exec closes every alias even after dup or
F_SETFD cleared CLOEXEC. UNIX rights transfer rejects the entire message
with EINVAL. Credentials and SID never confer control. Ordinary fork
inherits the parent's job. A thread clone shares its process's membership.
No operation removes a live member. A change of image, thread
leader, parent, SID, PGID, credentials or stop state leaves membership
intact. The kernel currently has no ptrace implementation.

The scheduler holds 64 jobs. Each PCB names its job and each process slot
has one pair of links. Fork checks admission and prepends the member under
the task table lock, after all fallible setup and before publication. A
broadcast starts at the current head and advances toward older members.
Removal advances the cursor if it names the departing member, before the
slot can be reused. SIGKILL seals and restarts at the head under the same
lock. A racing fork either joins the snapshot or rolls back. The last
departure marks the empty channel under the lock and wakes after release.
Poll links first and rechecks readiness before parking. A registration
inside epoll uses the epoll read mask even when the outer poll is native.

The last installed alias is detected under the files lock, including on
dup replacement, range close, exec and process teardown. With kill on close
this posts the same sealed snapshot without allocating. A retained poll pin
keeps the original job addressable for readiness across fd reuse but cannot
postpone the kill or recreate a controller. Without the option, the last
close leaves the members running. The slot returns to the pool when the
description and all live members are gone.

The native calls run under the kernel lock and signal gate. Files and open
description locks precede the task table. Signal delivery takes a PID from
the next member under the task table and releases it before operating
on the target. Housekeeping rotates among ready jobs and handles at most
eight targets per pass. Owed terminal signals have a separate budget of
eight retries with a cursor over slots and signals. Pending job dispatch
keeps the runtime out of idle and a post wakes CPU 0. SIGKILL uses the
existing group-exit request and CPU kick, including for parked and stopped
groups. The next eligible pick completes the exit. The dispatch limit
covers member selection and posting. Exit can still walk children for
adoption and scan processes for orphaned groups. Outside a job, fork and
exit take no extra job lock or allocation.

## Coverage

`scripts/test_process_jobs.py` runs slot pressure, snapshots, slot reuse,
randomized scheduler transitions and host-thread publication races. It
also checks the count after each exit in a job of 1,000 stopped processes.
The native job-control and poll fixtures exercise dispatch, Linux vfork,
caught TERM and HUP frames, signal return, rollback, stopped exits, close
and the poll check/link race. The debug process roadmap checks membership
and retirement. These are model checks.
Guest qualification must exercise the actual trap, return, IPI, user copy,
exec and descriptor paths, including abrupt controller death and large
stopped jobs. Measure masked time and fork/exit overhead on the target.

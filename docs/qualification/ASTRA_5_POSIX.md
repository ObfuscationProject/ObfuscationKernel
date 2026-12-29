# POSIX follow-up to os-test

## Signals and user entry

The measurements predate the joined branch. The branch already posts
return work and probes interruptible waits. It could still return on a
secondary CPU ahead of the terminal drain. A post after admission could
also leave one more user entry, even with a syscall result already in the
backend frame. See [return ordering](../modules/scheduler.md#publication-and-return-ordering)
and [locking](../modules/locking.md).

The hosted loop-cost model injects posts at each return boundary on
the scalar and ordinary paths. Its signal cases cover both sides of the
last entry check. It interleaves a directed or shared signal with activation,
sleep registration, classification and parking, checks for a queued probe
without audit repair, then rejects the old ticket after handler setup.
The secondary model exercises a remote sender, a terminal post, a real
window-size ioctl on a controlling PTY and the last master close. Use
`scripts/test_loop_cost.py --smp` for the signal cases with hosted spin
locks. The job-control model checks selection racing with housekeeping
for a deferred signal. These models use synthetic traps.

In guests, compare one and four CPUs. Run the 300-child hangup probe,
`pty/pty-hup-sighup`, `basic/termios/tcgetwinsize` and the master ^C
probe. Require 300 deaths by SIGHUP and no successful child exits. Check
that the resize handler has run on return. Pin the sender and receiver
apart and repeat with migration, sleep and a blocked mask. Inspect the
lock diagnostics and missed-probe counters. Only guest runs can check
actual interrupt delivery and the user return sequence.

## Mapping flags

The joined branch already had the stack and legacy loader hints and
exact placement for regular mappings. The VM model checks flag translation
for ten profiles, collisions with records, module mappings and reservations,
deferred versus locked backing, replacement, expansion and lock limits.
GROWSDOWN is refused as described in [memory](../modules/memory.md#linux-file-mappings).

In guests run mflags and repeat thread creation and join with glibc.
Race two exact mappings and require one EEXIST with the winner's data
intact. Check residency before first touch and under memory pressure.

## Clocks

The joined branch had RAW, BOOTTIME and both coarse providers. The Linux
sleep model checks the ten ABI profiles, including time32 and time64
where both exist. It exercises named clocks, missing targets, foreign
threads, copy faults, unsupported sleeps and a peer CPU wait with two
deadline probes. The interruption fixture checks claim and copyout.

In guests check clock_getcpuclockid and pthread_getcpuclockid with live
and joined workers, relative sleeps and TIMER_ABSTIME. Keep a target
blocked, then run it on another CPU. Check the CPU remainder on EINTR,
TAI against the installed epoch, and the syscall fallback from the vDSO.

## Standard descriptors

Only /dev/fd existed. The devfs terminal model checks the three additional
links, including listing, missing procfs and refusal of writes to a link.
The Linux process model mounts procfs and devfs, reopens /dev/null through
each alias and checks the dangling link after close. DeviceFileSystem now
embeds four link nodes in place of one.

In guests mount both filesystems. Test readlink, stat and open before
and after redirection, including a PTY and a pipe. Following a link still
depends on the procfs descriptor target being reopenable.

## Scheduling

Only affinity and yield were wired. The hosted Linux POSIX model drives
the generated syscall numbers and record encodings on all ten profiles,
including priority range, invalid pointers and identities, target thread
selection and inheritance, attribute sizes and unprivileged refusals.
ThreadControlBlock adds a sharing policy and reset-on-fork flag.

In guests run the pthread scheduling and sched interval tests, including
the raw probes for libc stubs. Compare CPU shares of contending workers
on one CPU. Check FIFO and RR refusal with and without privilege.

## Memory locking

The branch had two calls in pressure builds. The hosted adapter tests
drive all five and change RLIMIT_MEMLOCK with prlimit64 for each ABI.
The VM tests check partial overlap, sparse protection, failure during
population, ONFAULT, future mappings and unlock. The pressure model
locks a compressed page and checks its bytes, scanner exclusion and
reclaim after unlock. ProcessResources gains the future locking mode.

In guests use a non-root account with zero, one-page and larger limits.
Check successful current locks before first touch. Check ONFAULT after
touch, repeat under pressure, then unlock and verify reclaim. Exercise
fork, exec, brk, stack growth and fixed replacement at the limit.

## Queued signals, ppoll and terminal control

Both queue numbers existed without a handler. The process signal model
checks process and thread routing, coalescing, code restrictions, handler
payloads, full real-time queues, invalid targets and bad user memory. The POSIX adapter model round-trips the
siginfo fields on all ten profiles. The temporary-mask model supplies a
pipe wake and a caught signal in both orders, with and without a stop.
It checks handler state, EINTR, restoration and ticket retirement.

The terminal codec model checks the generated TCXONC numbers. The PTY
runtime model checks stop, start, poll, nonblocking writes and control
bytes on both ends. The comparison host accepted a same-session PID
without a group. The kernel requires a group in both personalities.
The PTY model checks EPERM and an unchanged foreground group for that
PID, ESRCH for an absent target and success after setpgid.

In guests run basic/signal, the AIO completion cases, both
ppoll-block-sleep orderings, basic/termios/tcflow and
pty/tcsetpgrp-wrong-member. Verify queued values in SA_SIGINFO handlers
and sigtimedwait, including MIPS and big-endian targets. Check a blocking
writer wakes on TCOON and a background slave ioctl takes SIGTTOU.

## File locks

The joined branch already decoded the three OFD commands. The hosted
Linux pipe model checks wide ranges, target record sizes, conflicts and
dup2 during copy-in on all ten profiles. The scheduler wait model covers
mixed and classic wait graphs, release at zero references and quota
failures. The module file signal model uses synthetic x86_64 traps. It
checks a close batch racing with reacquisition, fork and close-on-exec
descriptor handling, queued rights, interrupted waits, retry and SIGKILL
before and after wakeup. It also fills the record or flock table after a
wake and checks that ENOLCK releases the last pin. The socketpair debug
point checks that a pin holds the lock until final release.

The scheduler lock cases ran separately because an earlier assertion in
`test_resource_visits` failed with both the original and changed sources.
Failed fork calls `discard_fork`, which drains the embryo even when its
descriptor references have already rolled back. The assertion expects
the drain count to stay unchanged.

Repeat the 32 OFD cases in guests. Race dup2, signal delivery and close
on separate CPUs. Exercise actual execve and sigreturn with 32-bit
flock64 records and large offsets. The hosted checks cannot establish
those paths or hardware ordering. The module ABI stays at 108 in this
worktree. Review exported headers and rebuild the paired SDK at merge.

## SDK layout review

The module ABI stays at 108. These are changes in exported C++ headers.
Check sizes and offsets on each target when rebuilding the paired SDK.

| Type | Change |
| --- | --- |
| DeviceFileSystem | Four fixed link nodes replace the fd node. Kind appends standard_input, standard_output and standard_error. |
| ThreadControlBlock | SharingPolicy sharing and bool reset_on_fork follow nice. |
| ProcessResources | LockFuture lock_future follows age_revisit. |
| RawPtyTable::Pair | master_stopped and slave_stopped follow multiplexed. |
| Linux ProfileData | Operation adds 15 number slots. TtyIoctlOperation adds one request slot. TerminalIoctl and ConsoleControlOperation append flow. |

PendingSignalInfo keeps its layout and tags supplied codes separately
from trusted records. The ppoll continue generation is private to the
runtime.

## Other hosted observations

The focused standard-stream case passes. The wider Linux process model
also checks that a frozen task's open status file immediately stops
reading on an exit claim. That check failed with the original test body
as well. The current procfs source keeps the frozen image readable until
mm teardown. The exit check is unchanged.

The ordinary loop-cost runs pass. The extra spin-lock configuration is
scoped to signal handoff. Running the single-CPU network cost case with
these locks also enabled trips its existing counter assertion. The
network path and assertion are unchanged.

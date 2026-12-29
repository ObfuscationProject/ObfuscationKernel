# Entry, exit and signal cost

The supplied `whole-c790af3f` profiles cover the x86_64 release SDK on
one CPU. Each cost in a function row is per trap. Dividing by its rounded
call frequency gives an approximate cost per invocation.

| Profile | Activation | Deactivation | RetainedEntry::end |
| --- | ---: | ---: | ---: |
| getpid | 166 / 0.04 ≈ 4,150 | 160 / 0.04 ≈ 4,000 | |
| signal_self | 3,673 / 0.90 ≈ 4,081 | 1,927 / 0.48 ≈ 4,015 | 1,701 / 0.42 ≈ 4,050 |

The retained exit includes the other deactivations. In the self-signal
trace their two frequencies sum to the activation frequency. A self-signal
operation includes the return trap. The trace contains other traps too.
The supplied `poll1.txt` contains an `OKBENCH name=epoll16` line, so its
rows do not establish the cost of one poll.

## Stack checks

The old check read 512 pairs of 64-bit words per transition. The 64 KiB
usable stack, lease capacity and CPU count do not enter that loop. The
owner hash is used on reservation and release. The active slot is indexed
by CPU. Lock contention can still delay a transition.

| Work removed from the hot path | Coverage |
| --- | --- |
| Reading both entire canary pages at activation and deactivation | Four pairs of words cover both inner 32-byte edges at activation, repeat, detach, resume and deactivation. Contiguous overflow crosses an edge. A write skipping the edge may go unnoticed until preflight, a checked lease top read or retirement. Full checks precede reuse, and test-point builds check every transition in full. |
| Recomputing the full-page pattern at each offset | The low byte of the offset repeats every 256 bytes. Each of 32 expected words is compared with all 16 occurrences on both pages. Scrubbing and generation-specific initialization remain at owner change. |
| Rechecking an epoch separately for every bound | The owner alone reads an active record. Each backend validates the view and aligned bounds at admission. Capture checks the SP against the live view. The [IPC follow-up](astra-ipccost.md) reuses the x86_64 top and the pinned sole caller's identity proof for eligible scalar repeats. Generation, epoch, top, both inner edges and capture bounds remain live checks. The final observers require a valid capture. |
| Ending a retained activation after dispatching self-kill | Captured self-kill and signal return deactivate before dispatch. A fresh activation issues a new epoch, including on profiles requiring inactive ownership during signal preparation. |

Activation and deactivation still serialize changes under the pool lock.
An occupied CPU, active or detached lease, foreign owner or generation,
quarantine or exhausted epoch cannot authorize reuse. Deactivation revokes
the view even on edge corruption. See [SMP ownership](../modules/smp.md).

## Turn length and entry work

The former ceiling of 32 entries forced a full handoff on an otherwise
quiet stream. The observed average of about 25 includes setup and short
turns. The 783 traps cover 640 timed calls plus other work. The aggregate
cannot identify the stop reason for each turn.

An advancing clock now allows up to 256 entries. A stalled clock still
stops at 32 consecutive unchanged samples. The 2 ms granule, earlier
deadlines, timer traps, peer checks and final work publication check in
the [scheduler contract](../modules/scheduler.md#bounded-return) remain.
The turn starts before housekeeping. Ordinary dispatch checks elapsed
time again before re-entry. Immediate calls share an accounting interval
and sample once per admission. In the trace, `monotonic_nanoseconds` and
its underlying clock sample both occur about 1.25 times per trap. Counting
both rows as separate time readings would double count the same sample.

Intermediate Linux traps look up only the operation. The observers classify
the final syscall. Each entry still publishes the root, checks executable
translation and enters RCU. On the three SMP backends the trap resumes RCU
before servicing interrupts. The wrapper covers refusal and the other
backends. The x86_64 backend reuses the validated space inside the user
window and bypasses IRQ completion for the synthetic syscall vector.

## Signals

* Resident `rt_sigprocmask` uses a nonblocking signal hold. It decodes
  target words, including big-endian 32-bit words and the 128-bit MIPS
  set. Both old and proposed masks must block every queued signal. A
  change in eligibility, invalid arguments, a cross-page output or copy
  recovery goes through dispatch. Staging until the single-page oldset
  store succeeds preserves aliased input for retry. Normal dispatch
  retains the new mask on an oldset fault.
* For a caught, unblocked self-kill the sole running leader has same-group
  permission and no sibling or parked waiter to notify. With no older
  signal, stop, fatal request or work post it can queue SI_USER, encode
  the successful kill and deliver under one hold. Job-control signals,
  other targets, multiple threads and deferred work keep normal routing.
  A valid sigreturn installs its own result. The [IPC follow-up](astra-ipccost.md)
  also admits these frames on the pinned x86_64 backend. Other profiles
  retain the capture and dispatch boundary.
* The running CPU pin and matching PID identify the signal owner under
  the gate. Production already indexes other live owners by process slot.
  The linear owner search is a fixture or unbound-runtime fallback.
  The old realtime fallback search walked signal numbers 32 through 64
  or 128 even with an empty queue. A mask now indexes fallback tickets.
  Directed priority, synchronous priority, realtime order and consumption
  against the original owner and sequence remain.
* Delivery borrows the action table and snapshots one action. Fork and
  exec still manage the whole table. Wait decoding reads four arguments.
  The x86_64 codec avoids copying an FP bank that would immediately be
  reset or replaced. The backend's private capture, staged handler,
  validated restore and user-visible register images remain distinct.
  No shortcut trusts a user frame or omits architecture readiness checks.

Exported headers change inline code and helpers. Exported object layouts,
the user frame, signal wire formats and module ABI number are unchanged.
The private process queue adds one 16-byte mask per signal owner.

## Validation boundary

The [loop model](ASTRA_LOOP_COST.md) checks captures, activations, picks,
clock reads, elapsed charges and work posts. The pool model checks all
8,192 canary bytes, stale views, epoch exhaustion, reuse and concurrent
leases. Queue and frame models cover fallback tickets, mask and siginfo
byte order, handler masks, alternate stacks, FP data and invalid returns.
These checks cannot measure guest instructions.

Build all ten profiles, boot standalone and consume the matching release
SDKs in the OS. Repeat the one-CPU x86_64 instruction counts with fresh
profiles. Check the activation and deactivation pair below 200 instructions,
getpid below 1,200, sigmask below 3,000 and signal_self below 20,000 per
operation. Recheck poll1 and empty futex wake with matching benchmark names.
Exercise real IRQs, clock progress and stalls, accounting, deadlines, remote
work, preemption, shootdowns and RCU under sustained calls. Verify nested
and alternate-stack handlers, masks, SA_SIGINFO, SA_RESTART, TLS, FP and
vector patterns, bad frames and concurrent sends on each applicable target.
Keep receipts in ObfuscationEvidence.

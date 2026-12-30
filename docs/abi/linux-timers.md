# Linux interval timers

The Linux personality implements `ITIMER_VIRTUAL`, `ITIMER_PROF`, `ITIMER_REAL` (`setitimer`, `getitimer`,
`alarm`) and the POSIX timer calls `timer_create`, `timer_settime`
(`timer_settime32`, `timer_settime64`), `timer_gettime` (`timer_gettime32`,
`timer_gettime64`), `timer_getoverrun` and `timer_delete` on all ten profiles.
`scripts/generate_linux_abi.py` cross-checks every number against Linux 6.13.4;
`alarm` exists only on i386, x86_64, mips, mips64 and ppc, the time32 variants
only on the 32-bit profiles that have them, and rv32 has only time64. Native
processes do not take these calls.

## Contract

The reference is Linux 6.13.4 `kernel/time/itimer.c` and `posix-timers.c`.

- Wire records (`ok/abi/linux_timer.hpp`): `itimerval` is four target longs,
  interval first, with microseconds; `itimerspec` is the legacy two-long or the
  `__kernel_timespec` form, the time64 form ignoring the high `tv_nsec` half on
  32-bit ABIs. Seconds must be nonnegative and the sub-second field below one
  second, else `EINVAL`. Values saturate at KTIME_MAX. `timer_create` reads the
  whole 64-byte `sigevent`; its value word round-trips in target byte order.
- Order of checks follows Linux: copy-in (`EFAULT`) before validation
  (`EINVAL`) before timer lookup (`EINVAL`); `setitimer` and `timer_settime`
  apply the new setting before copying the old one out, so a bad old pointer
  returns `EFAULT` with the timer already changed.
- `timer_create` takes `CLOCK_REALTIME`, `CLOCK_MONOTONIC`, the process and
  thread CPU clocks and the negative PROF, VIRT and SCHED clock IDs accepted by
  `clock_gettime`. A thread clock names a live thread in the creator's group.
  A process clock can name another live process. The clock is resolved at
  creation independently of the notification target. MONOTONIC_RAW,
  REALTIME_COARSE and MONOTONIC_COARSE return EOPNOTSUPP at creation.
  Notification supports `SIGEV_SIGNAL`, `SIGEV_NONE`, `SIGEV_THREAD`
  (process-directed, as the kernel sees it) and `SIGEV_THREAD_ID` with a live
  thread of the caller. A NULL `sigevent` is `SIGALRM` with the timer id as
  `sival_int`. `timer_create` returns 0 and writes the id through its third
  argument. Ids count up per process from 0. Allocation and collision
  checks both advance from `INT_MAX` to 0, skipping live ids. An id is
  consumed even when the `sigevent` is then refused or the id cannot be copied
  out. `alarm` returns the old remainder, rounded, as an `unsigned int`.
  Eight POSIX timers per process; the next `timer_create` fails `EAGAIN`.
- ITIMER_VIRTUAL counts process user CPU time. ITIMER_PROF adds system
  time. Runtime housekeeping samples owners running or just charged for a
  completed slice and sends SIGVTALRM or SIGPROF in the profile's
  numbering. Periodic deadlines advance across
  missed intervals while standard signals coalesce. A zero initial value
  disarms either CPU timer and preserves the supplied interval for
  `getitimer`. Disarming ITIMER_REAL clears its interval.
- Bases: `ITIMER_REAL` and `CLOCK_MONOTONIC` timers run on the monotonic clock,
  as does a relative `CLOCK_REALTIME` timer (`common_hrtimer_arm`). A
  `TIMER_ABSTIME` `CLOCK_REALTIME` timer runs on the wall clock, so
  `clock_settime` moves its expiry; while the wall clock is unavailable it
  waits, and arming one returns the clock's error.
- Signals: `ITIMER_REAL` sends `SIGALRM` as `SI_KERNEL` to the process
  (`it_real_fn`). A POSIX timer queues one record with `si_code` `SI_TIMER`
  (-2; -3 on MIPS, where -2 is `SI_ASYNCIO`), `si_timerid`, `si_overrun` and
  `si_value`, to the process or its `SIGEV_THREAD_ID` thread. Each directed
  attempt checks that the target is live and active before any signal
  effect. If the target has exited, even a first expiry for `SIGKILL`,
  stop or continue leaves the surviving threads alone. Admission is
  that of `kill` and `tgkill`: an ignored, unblocked signal is dropped, and an
  expiry no thread can take yet (every unblocked thread in a wait that does
  not admit signals) stays owed with a retry deadline one millisecond
  later. A SIGCONT or stop expiry applies its job-control effects once
  (a retry only queues), and
  the opposite CONT or stop discards an owed expiry like a queued record, so
  an interval timer rearms as at a dequeue. Init drops an unblocked `SIG_DFL`
  terminating expiry, process- or thread-directed (`SIGNAL_UNKILLABLE`).
- Rearm: an interval timer rearms when its signal is dequeued, forwarding its
  expiry on the original grid past that time; the intervals it skipped are the
  `si_overrun` of that signal and `timer_getoverrun` afterwards (clamped to
  `INT_MAX`). While a signal is queued no second one is queued. `getitimer`
  reports an expired `ITIMER_REAL` as inactive until then; `timer_gettime`
  forwards a signalled or `SIGEV_NONE` interval timer past now and counts what
  it skipped. A one-shot timer past its expiry but not yet served reports 1 ns
  (`timer_gettime`) or 1 µs (`getitimer`).
- `timer_settime` and `timer_delete` drop the record the earlier setting
  queued (Linux 6.13 drops it at dequeue via the signal sequence); `setitimer`
  leaves a queued `SIGALRM` alone. An ignored interval timer parks until its
  signal is unignored, then queues with the overrun it accumulated; an ignored
  `ITIMER_REAL` stops, keeping its interval for `getitimer`. A queued record
  that `sigaction` discards because its signal became ignored parks the same
  way, blocked or not, and queues again once the signal is unignored
  (`posixtimer_sig_ignore`); an expiry still owed counts as queued, as Linux
  queued it at the expiry. A discarded `SIGALRM` was never dequeued, so
  `ITIMER_REAL` stays expired, while one dequeued before the discard had
  already rearmed it. A timer whose `SIGEV_THREAD_ID` target exited with its
  record queued stays signalled and never rearms; one whose record the target
  dequeued first rearmed at that dequeue.
- `fork` inherits no timer. `exec` deletes the POSIX timers and their queued
  records and keeps all three interval timers. The id sequence continues. Process exit
  deletes everything.

## Mechanism

`ok/time/interval_timer.hpp` holds one timer's state with no signal state;
`src/user/runtime/timers.cpp` owns a side table per process and serves the
calls. Housekeeping expires due timers, queues their signals through
`private_timer_signal`, refreshes pending overruns and settles records
removed since the last pass. Under the signal gate, handler delivery,
`rt_sigtimedwait` and `signalfd` sample the selected POSIX timer's clock
again. They use the updated overrun for the frame or return record and
keep the original queue ticket for validation. Successful consumption
rearms the interval timer past that sample and publishes its next deadline
on the consuming CPU. The same accounting applies when `sigsuspend`
drains an ignored occurrence or init drops a queued default-fatal
signal. Job control uses the same dequeue path for a default stop and
for opposite-family signals flushed by a stop or continue. Even an expiry
still owed to a full queue advances on its original grid at the flush.
A disposition change to ignore parks the affected timers before removing
their records. Cancelling a POSIX timer removes its record without
rearming it. If an interval timer shared that pending SIGALRM, it rearms
at the removal time.

The kernel reports `OK_TIMERS scope=hardware
armed=… expired=… signalled=… rearmed=… retried=…` with its interrupt report
once a timer was armed.

The process key holds the earliest armed signal-producing wall or
monotonic expiry and any outstanding retry deadline. Other timer calls
cannot push a retry back. Queued records wait for dequeue and parked
intervals wait for a change of disposition. Neither asks for idle work.
Absolute realtime timers use a paired wall and monotonic sample to project
their next expiry. A successful clock setting wakes CPU 0 and requests
one review of the affected slots, including timers that lacked a wall
sample. Without a sample those timers contribute no wake target.

Arming a local CPU timer or rearming a POSIX interval at dequeue posts
work to running owners. On PC profiles a thread budget limits that
thread's next shot. A process budget uses the remaining CPU time divided
by the maximum concurrent consumers, rounded up. A sole thread consumes
at rate one. The shot requests a check. Only a fresh CPU sample can
expire a timer. After a charged slice a secondary reviews the process under
the signal gate if it holds the kernel lock.
Otherwise CPU 0 owns the deferred review. The first remote handoff posts
return work to CPU 0 and interrupts its idle window, kicking it if needed.
Only CPU 0 checks the deferred queue before idle. A sleeping process
with only local CPU timers has no wall deadline and can remain asleep.
A signalling timer on another process uses one shared probe per owner
every 10 ms while armed. CPU-clock sleeps use 1–10 ms deadline probes.
Both reuse the scheduler heap on CPU 0 and resample the named clock.
A quiet `SIGEV_NONE` timer is evaluated on read. Dequeue and overrun
calculations use the same clock as the original arm.
Interval and POSIX calls run without the kernel lock. Local accesses
share signal admission and lock the process slot. Creation and pending
queue operations take exclusive signal admission. A selected owner may
service a due timer before user entry. A concurrent housekeeping pass
checks the current row again before sending. See [locking](../modules/locking.md).

## Limits

- Expiry still runs in a runtime step. Idle hardware can wake that step
  earlier for an armed timer. Running code and interrupt latency can delay it.
- POSIX timers on `CLOCK_BOOTTIME`, `CLOCK_TAI` and alarm clocks are
  unsupported. If a named CPU clock disappears, sampling fails and
  service drops the arm. There is no final sample at foreign target exit.
  See [tickless progress](../qualification/CPU_TIMERS.md) for timing limits.
- A legacy-numbered timer signal holds one queue slot: a second timer (or a
  `kill`) with the same number waits until the first is dequeued, where Linux
  queues both records.
- `sigpending` stops showing a record that `timer_settime`/`timer_delete`
  dropped; Linux keeps it visible until the dequeue discards it.
- An `ITIMER_REAL` stopped because its `SIGALRM` was ignored or discarded
  stays stopped until `setitimer`; Linux restarts a periodic one when any later
  `SIGALRM` (from `kill`, say) is dequeued from the process queue
  (`posixtimer_rearm_itimer`).
- A parked timer queues again once its signal's action is no longer ignored,
  including a handler that replaces the default action of a signal ignored by
  default; Linux requeues only when the old action was an explicit `SIG_IGN`.

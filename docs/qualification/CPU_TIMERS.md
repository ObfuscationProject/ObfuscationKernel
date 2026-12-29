# Progress without a periodic tick

An uninterrupted user entry can outlive every thread that observed its
start. A CPU clock reader can sample the open interval itself. Work that
has to run without a reader needs an owner and a way back into the kernel.

## Interrupts and bounds

The bounds below describe **when service is requested** with working clocks
and interrupt controllers. Add hardware rounding, interrupt masking, time
to acquire locks and time to run the responsible queue. There is no finite
worst-case delivery time if a CPU stops servicing interrupts or holds a
needed lock indefinitely. Signal generation and running a user handler are
separate events. Masks, stops and pending records can delay delivery.

* On i386 and x86_64 the user owner takes the earliest PC one-shot.
  LAPIC vector 0xef fires locally. CPU 0 can use PIT mode 0 IRQ0, also
  used for backup. User entry has a 10 µs minimum countdown. Long arms
  can be split by the PIT range or a secondary's 20 ms backup check.
  Competition, deferred service and polling use a 10 ms ceiling.
  A lone user with no obligations can run with the timer disarmed.
* Other user backends retain their entry watchdogs. Aarch64 and arm32 use
  CNTP PPI 30 at about 10 ms, rv64 and rv32 use MTIP after 100,000 mtime
  counts, loongarch64 uses TCFG at about 10 ms, mips and mips64 use CP0
  Compare after 1,000,000 Count increments, and ppc uses the BookE
  decrementer after 4,000,000 ticks. Convert counts at the platform rate.
  A CPU budget there gets reviewed at the next return, with up to one
  watchdog interval of extra user execution per running CPU.
* A remote **kick** or **reschedule** sends an IPI on x86_64 (LAPIC 0xf0),
  aarch64 (SGI 1) or rv64 (MSIP). Other profiles have no remote owner.
  A post before PC user admission prevents an unbounded shot, even if
  the IPI was already consumed. A later post interrupts the advertised
  entry. Signal admission also checks its own veto. Idle admission either
  sees the work or is interrupted. UP admission uses masked checks.
* The **heap** is the scheduler deadline queue. An earlier head posts to
  CPU 0 and cancels its idle window, with a kick when remote. CPU 0
  includes the head in the PC user shot and in the architecture's
  [idle one-shot](../modules/interrupts.md#interval-timers). Idle has
  no general tick. Malta still guards Count wrap at 0x7fffffff counts.

| Event | Responsible code and wake path | When it makes progress |
| --- | --- | --- |
| RLIMIT_CPU | The timer row follows the process. Setting a limit posts to owners, including a kick of remote runners. CPU 0 reviews an already exceeded limit even for a parked process. | At the next CPU budget check. SIGXCPU at the soft threshold, then once per further whole CPU second. A reached hard threshold wins and requests SIGKILL without queue admission. |
| ITIMER_VIRTUAL and ITIMER_PROF | The running process projects the remaining user or total budget into its shot. A charged slice requests service locally or hands it to CPU 0 with a post and idle wake. | First shot at remaining ns divided by maximum parallel consumption, rounded up. A fresh sample decides expiry. A failed enqueue gets a 1 ms heap retry. A sleeping group spends no budget. |
| Local POSIX CPU timer | Same owner and budget path. An arm or interval rearm at dequeue posts to owners. A thread clock limits only the named thread. | Rate one for a thread or sole process member, otherwise bounded by configured CPUs and thread slots. The creating thread and notification target can differ. A queued interval waits for dequeue. |
| Foreign POSIX CPU timer | CPU 0 probes an armed signalling timer through the heap. SIGEV_NONE needs only a reader. | Initial review, then a 10 ms probe per owner while armed. Elapsed wall time alone cannot expire it. |
| CPU clock_nanosleep | The heap makes the waiter runnable for a probe. The resuming CPU rereads the named CPU clock. | Every 1–10 ms until the target reaches the requested value, disappears or the wait is interrupted. No completion bound for a clock that stands still. Sleeping on one's own thread clock is rejected. |
| clock_gettime of another process | The caller pins the named group and samples all live intervals under the task lock. | During the read, without interrupting the target. VIRT includes provisional user time. PROF and SCHED include full residency. |
| getrusage, times, PID/stat and task stat | The reader settles long open entries under the task lock and advances the start, as in 83b39ca9. | On read. Each unclassified tail can lag by less than 100 ms until the next read or return. Reap and switch-out consume the remaining time once. |
| /proc/stat | The reader samples each online CPU's open user, idle or system interval inside its sequence check. | On read, including an ongoing halt. No target interrupt. |
| Load average | Housekeeping, Linux sysinfo and procfs readers commit elapsed five-second periods under the table lock. | First observer in a new period. Missed periods use the current runnable count. There is no historical reconstruction or sampling interrupt. |
| First competitor and virtual runtime | The destination queue timestamps its first waiter, posts work and requests reschedule. The owner accounts the overlap at switch-out. | On reschedule IPI or the bounded entry if the post won admission. The next pick sees the contested charge. A vanished queue of stolen waiters leaves no debt. |
| Stop, continue and kill | Job control publishes the stop or pending group exit, posts to owners and kicks remote CPUs. Continue reopens dispatch. | Next return and pick. A stopped group cannot dispatch ordinary user work. Exit waits for surviving owners to release their slots. |
| Exec, group exit, freeze and vfork suspension | The transition owner freezes dispatch before kicking siblings. Each sibling must put itself off CPU. A borrower releases the suspended parent on exec or exit. | Immediate kick, renewed every 2 s in group quiescence. No forced success. A waiting vfork freeze attempt backs out after about 50 ms or one million iterations. Borrow duration is unbounded. |
| Signal suspension | Signal generation probes eligible waiters and posts the runnable work. An unblocked caught signal interrupts sigsuspend. | On signal generation and the next dispatch, with no deadline for an absent or ignored signal. Platform sleep and resume have no implemented suspend-duration source. |
| Shutdown | The coordinator closes step admission, posts work before kicking every active peer and waits for step completion. | At the next boundary or failure after 2 s or one million rounds. |
| RCU | User and idle windows provide quiescence. A request posts to the CPU 0 task loop and wakes it. Active kernel readers must pass a checkpoint after leaving. | At the covering grace period and subsequent callback dispatch. No fixed time bound. An IPI alone gives no credit. |
| CPU hotplug | A request posts to CPU 0. Scheduler removal precedes a park post with kick and reschedule. The target closes its own user window, retires from RCU and parks. | Up to 2 s for the user generation and 2 s for park acknowledgement. Restart waits up to 2 s for admission and 500 ms for a ping. Timeout cannot retire a peer's RCU membership. |
| Console and logs | Direct writes and echo are synchronous. A console device IRQ posts input work, or polling requests a turn within 10 ms. Each owner flushes staged diagnostics before backend entry and at step end. The OOM recorder posts CPU 0 for another log pass. | Newline, full buffer, next entry or step end for diagnostics. OOM console output is immediate. File append is best effort on a subsequent unlocked pressure-enabled pass with frames available. No persistence guarantee. |

## Hosted coverage and outstanding checks

The x86_64 target of `scripts/test_linux_timers.py` uses the real scheduler,
runtime timer and signal queues with hosted locks, an injected clock and
mock user memory. `tests/host/linux_timers_tests.cpp` repeats these cases
with 1, 2 and 4 logical CPUs.

* `cpu_budgets` checks the first projected deadline, no early expiry,
  aggregate user and total limits, thread binding, POSIX overrun and
  rearm, soft signals and hard exit. `lower_limit` changes an already
  exceeded budget with SIGXCPU blocked.
* `live_readers` advances six seconds without a trap and reads the Linux
  usage records, sysinfo and procfs provider, then checks the settled total.
  `foreign_clock` lets a named clock stand still, then run, and checks
  sleep reprobing, POSIX notification and all three named process clocks.
* `arrival` introduces a waiter after a minute alone. `transitions`
  checks stopped dispatch, kill and the exec, exit and vfork freeze paths,
  simulating each sibling's own return. `signal_suspend` checks a parked
  sigsuspend wake through the run queue and the staged EINTR result.
* `quiet_cpus` consumes a shutdown kick before user admission, drives
  callbacks across extended quiescence, submits a hotplug request and
  checks the park post and local departure. `output_before_entry` checks
  a partial line inside the mock backend and an OOM log handoff.
  Existing cases in the same target exercise deferred timer review and
  ignored-signal suspension.

Logical CPUs are stepped in a chosen order. The model checks posted IPI
reasons, software deadlines and state transitions. Guest or hardware
checks must cover actual IRQ and IPI delivery, watchdog frequency, timer
retention, simultaneous entry races, signal frames and handlers, fork and
exec images, vfork borrowing, real AP park and restart, RCU under load
and physical console drain. A paired SDK build and OS workload are
separate integration checks.

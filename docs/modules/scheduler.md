# Process Scheduling

`ok::sched::Scheduler` is the build-time alias
`BasicScheduler<RoundRobinPolicy>`. `SchedulerPolicy` is a C++ concept requiring
`pick_next(processes, current_pid, cpu) -> Result<ProcessId>`. Alternative
algorithms instantiate the template with their own policy; they do not inherit a
virtual interface. Each scheduler owns its policy by value. `set_policy()`
replaces policy state of the same concrete type, without switching algorithms
through a runtime base pointer. The default policy is priority-aware and keeps
round-robin fairness among equal-priority runnable processes.

`SchedulerState` provides nonvirtual process/thread storage and shared dispatch
bookkeeping. The template directly invokes its concrete policy and then this
shared mechanism, avoiding both a vtable call in task selection and duplicated
storage code for each policy. This policy chooses process records for
`schedule_next_on_cpu`. The native step calls `SchedulerState::pick(cpu)`
on the active user queues. The runtime owns user entry and trap return.
See [time fairness](#time-fairness) and [bounded return](#bounded-return).

`SchedulerState` also owns the console and PTY terminals and the
process stop overlay. See [terminals](tty.md).

`Kernel::boot` configures one CPU and creates the idle record.
`Kernel::publish_cpu_topology` updates the configured and online sets.
`Kernel::tick` skips remote CPUs when several CPUs are online.
Process records carry priority, CPU affinity,
dispatch counters, last CPU, and per-thread dispatch accounting.
`Scheduler::create_thread()` adds additional runnable threads to an existing
process, and `current_tid(cpu)` exposes the selected thread on each CPU. CPU
accounting is owned by the scheduler rather than by `top`: idle and passive
kernel daemon records are sampled for scheduling state but are not counted as
busy work. `cpu_stats(cpu)`, `cpu_usage_percent(cpu)`, and
`process_usage_percent(pid)` provide the fixed-capacity accounting used by the
kernel task manager. `cpu_stats(cpu)` reads the PID, TID and dispatch counters
from one sequence-protected sample. Leaving a CPU clears both IDs and keeps
its counters. When a worker execs, the sample switches to the leader's
TID without counting another dispatch.

Subsystems that need to create schedulable work should enter through
`Scheduler::spawn(ScheduleRequest)`. The request applies the process name,
initial context, background/user credentials, priority, and CPU affinity in one
validated operation, so later loaders and runtime services do not need to stitch
together process creation policy by hand.

`DriverManager` registers built-in drivers as `drv:<driver-name>` background
kernel daemon processes. `ModuleManager` registers non-core modules whose
manifest uses `ModuleExecution::kernel_process` as `mod:<module-name>`
background kernel processes through the generic spawn interface. CPU-rendered
modules such as `kernel-gui` can request per-CPU worker threads, while passive
driver/module daemons remain visible without inflating CPU usage. Scheduler
process records now carry credentials;
kernel-space process records are visible in debug-shell `ps aux` only while the
shell session is using the `kernel` debug user. The debug shell `kill <pid>`
command forcefully removes non-protected process records and asks kernel-owned
UI records such as `fm:<user>` to close their surfaces; kernel-space records
require the `kernel` debug-shell user. Supervised `drv:*` and `mod:*` daemon
records are recreated after a kernel-user kill, and each restart is logged to
the console and `/tmp/kernel.log`. Each GUI debug shell registers as its own
`oksh` process with isolated session credentials. UI processes created by the
`kernel` debug user are recorded as kernel threads with address-space ID 0.
UI processes created by `root` or another normal user are recorded as
`user_process` instances with a distinct address-space ID and user-mode context.
GUI file manager launches create distinct `fm:<user>` processes using the
credentials active at launch time; `fm` launched from the shell makes only its
launching `oksh` wait for new commands until the file manager exits, while the
shell process remains runnable for terminal I/O.
Task monitor applications follow the same rule: `taskman gui` uses `tm:<user>`
and `top gui` uses `top:<user>`, with each GUI launch getting its own scheduler
process and surface. Their TUI modes render synchronously in the shell without
creating module records. GUI monitor auto-refresh is throttled by the kernel
tick; user-driven redraws such as open, resize, and scroll still render
immediately. The GUI monitor samples scheduler counters per refresh, so displayed
CPU percentages are interval deltas rather than ever-growing boot averages.
Linux [CPU accounting](process-resources.md#cpu-accounting) uses the
monotonic clock at CPU slot occupation and release. User entry and trap
return delimit the user portion. The remainder is system time, including
work spent in the kernel while the thread still occupies the CPU. A read
includes running stretches under the process task lock. An exited record
still on a CPU contributes its slice until the slot is vacated. A worker
executing a new image transfers its thread counters and running slice to
the surviving leader slot under the same lock.

`python3 scripts/test_static_dispatch.py` runs host model tests under all ten
architecture profile macros. It exercises the default policy and an independent
stateful policy, priority/affinity, noncopyable scheduler ownership, invalid CPU IDs,
and compile-time rejection of a policy with an incompatible signature. These
tests are not hardware preemption or SMP evidence.

## Task storage

Only the anchors in `include/ok/sched/task_table.hpp` are permanent.
A process block and its allocated thread banks have stable addresses.
Slot reuse can change the address and always changes the identity.

Debug scheduler fixtures borrow the boot frame allocator. A scope guard
vacates their simulated CPUs, exits remaining processes and reaps their
slots on every return, including early test failures.

- 1,024 `ProcessSlot` anchors hold the task lock, identity, lifecycle, pins,
  group transition state and placement and affinity mirrors. A next-fit
  bitmap reserves an embryo before allocation. The PCB and the process's
  private runtime fields occupy a charged direct-map run. Failed preparation
  returns the run and slot before the PID can become visible.
- Publication takes the task table and task locks in that order. Indexed
  lookups validate the identity and lifecycle. `find(pid)` needs the kernel
  or table lock unless the caller owns the CPU slot. Other callers use a
  pin. Scheduling policies iterate visible processes in slot order.
- `ProcessPin` (`SchedulerState::pin(pid)`) holds a [live, zombie] slot. Reap
  marks the slot reaped and frees it at once when no pin is held; otherwise
  the last unpin frees it. A reaped slot is invisible to lookups but keeps
  its pid and PCB. Reap does not refuse while UNIX receives or descriptor
  reservations are prepared elsewhere, because no other record moves.
- A PCB holds eight TCBs inline. Three additional banks of eight bring
  the limit to 32. Use `thread_slot` across bank boundaries.
  Slot 0 is the group leader (tid == pid).
  `slot_state` is free, embryo (reserved, unused until clone prepares in
  place), live or exited. `live_threads()` yields live slots,
  `thread_records()` live and exited ones, `leader()` slot 0 whatever its
  state, `main_thread()` the leader while it lives and else the lowest live
  slot. Thread creation and exit check the stored process lifecycle without
  reading siblings' scheduling states. Exit checks the retiring thread's
  state and CPU under its task lock. A later clone reuses the first
  exited record that holds nothing, and exec clears every sibling slot.
- `ThreadHandle{index = slot * 32 + thread, tid}` names a thread while that
  slot holds that tid (`thread_at`). `WaitTicket` carries the same index, so
  `complete_wait` finds its waiter without a search; a ticket armed outside
  `register_current_wait` (no index) is still found by its identities.
  Detached channel batches carry the PID as well as the slot, TID and
  low 32 bits of the wait generation. The waker validates the slot and
  identities and claims the full ticket under one task hold. Deadline
  batches already have the full generation and go straight to the claim
  or probe. Both check the live owner under the task lock.
  Signal interruption distinguishes a matching completion from a stale
  ticket under the task lock. See [locking](locking.md).
- A pipe or UNIX stream waiter links its ticket before checking the ring
  under the pipe lock. It drops that lock before completing a ready ticket.
  Each bucket lists one FIFO per channel. A wake looks through FIFO heads
  and detaches up to 16 tickets from the matching channel. If more remain,
  it puts that FIFO first for the next batch. An empty SMP bucket can
  acknowledge a wake without taking its lock using the [first insertion
  handshake](locking.md). A populated bucket takes one lock per batch.
  Insertion and owner removal at either end can inspect one head per
  colliding channel.
  A wake records the bucket's last insertion sequence with its first
  batch. Later batches stop at that cutoff, leaving new and rearmed
  waiters for another wake. Completion runs outside the bucket lock.
  Channel and deadline completions collect destination CPUs in a mask
  and notify each once per batch after releasing the task locks. Probes
  keep their own placement and notification rules.
  Exit and exec retire a waiter's queue membership and reset its wait under
  the task lock, so a racing completion cannot leave a retired slot queued.
- A step can expire due thread tickets under the signal gate before taking
  the kernel lock only when display service is not due. Process timer keys remain
  in separate queues. All published minima contribute to the next deadline.
  When display service is due, the locked pass
  publishes [seat readiness](display-input.md) before expiring tickets.
- Each CPU has a `CpuSlot`: pid, tid, PCB and TCB pointers and its dispatch
  counters. The CPU publishes dispatch counts with its accounting times
  under the same 32-bit sequence counter. Occupying a CPU takes a
  pin on the process slot that vacating it drops. Exit vacates only the
  calling CPU's binding. Before changing lineage it checks the group's
  placement mirrors and freezes dispatch under the task lock. A remote
  selection makes administrative exit, exec or `block_process` return
  busy. Blocking checks placement before changing any thread and vacates
  only the caller's slot. Reap and
  automatic detachment require all mirrors to read `no_cpu`.
  The POSIX service reads
  its caller from there (or from an explicit per-CPU binding,
  `bind_cpu_caller`), never by searching the table.

Model tests: `scripts/test_task_table.py` (slot lifecycle, pins, ranges; a
host-thread race of pins against reap and reallocation with the real lock)
and `scripts/test_thread_lifecycle.py` (stale handles and tickets after slot
reuse, pins against reap, exited-slot iteration).

## Per-CPU run queues

`SchedulerState` owns one `ActiveRunQueue` per CPU. It links nodes in
the queued TCBs. Removal under the queue lock detaches the node before the
TCB can be recycled. Picks carry only a checked handle across unlock.
Each queue has its own `run_queue` lock (rank 56, a
`RankedSpinLock` on every profile so that the exported layout is one),
selected at build time through `SchedulerRunQueue` and constrained by the
`RunQueue` concept; every queue operation takes only that lock, so no path
holds two queue locks. A queue keeps an atomic mirror of its entry count,
which idle checks and victim choice load without the lock, and a `closed`
flag: the queue of an offline CPU refuses pushes.

### Time fairness

Under contention a turn can hold several calls. Plain FIFO would give a
computing thread a 10 ms quantum for each short turn of a peer. The queues
share CPU time. Each has a virtual clock that advances by contested CPU
time divided among those waiting. A first queued arrival records the
monotonic time under the queue lock. At switch-out only the overlap of
that nonempty interval with the slice advances the clock and adds weighted
debt to the runner's `fair_lag_ns`. A long solo prefix still counts in full
for usage and budgets. If all waiters leave before switch-out, the queue
forgets that contention. Lag shrinks while the thread sleeps. `pop` takes the
thread furthest behind; threads within `fair_granule_ns` (2 ms) of it run in
FIFO order, so short turns alternate. A
sleeper is at most `fair_credit_ns` (5 ms) behind the clock when it wakes, and
no single call puts a thread more than `fair_debt_ns` (250 ms) ahead. New
threads and forked children start at their creator's lag. An entry's position
does not move while it waits and the clock reaches it after a bounded amount of
others' work. A steal takes the entry the victim would run next and carries its lag
over. Without an accounting clock (the hosted models) the default is FIFO.
The `priority` field still orders kernel records only. Linux getpriority
and setpriority select a thread, process group or real UID. Nice values
range from -20 to 19 and are inherited on fork and clone. Each step up
charges about 25 percent more virtual runtime. CPU usage is unweighted.
The raw getpriority result is 20 minus the lowest matching nice value.
Raising priority requires root.

The Linux time-sharing policy is per thread. See
[linux_scheduling.hpp](../../include/ok/user/linux_scheduling.hpp) for
`sched_setscheduler`, `sched_setparam`, `sched_setattr` and their queries.
A zero TID selects the caller. The task lock protects the selected
thread's policy, reset flag and nice value. SCHED_OTHER uses the
normal wake credit. SCHED_BATCH and SCHED_IDLE resume without negative
lag or an immediate IPC handoff. IDLE pays five times the virtual charge
of nice 19. Both still share the bounded fair queue. Fork and clone
inherit the policy and nice value. RESET_ON_FORK clears a negative nice
value for the child and the flag itself. Leaving IDLE requires root.
No real-time class or bandwidth reservation is available.

Playback refill can break a FIFO tie once. On the running stream's writable
edge the node names the last writer by its non-reused thread ID. A local pick
may prefer that thread within the same 2 ms granule. It keeps its normal
charge and quantum. Steals keep the usual ordering. Picking the writer,
leaving refill readiness or revoking playback clears the hint. The hint is
advisory and a racing pick can miss it. File wakeups are independent.

### Bounded return

Each admitted CPU in the unlocked kernel loop can retain the slot, the
thread pin and the entry-stack activation across completed syscalls. The
public single step and forced kernel-lock dispatch still yield at the first
trap. A competing thread already on the queue normally gets a scheduling
point at the first trap at or after 125 µs from step start. The minimum
applies only to competition. A local peer behind the running thread by
at least 125 µs of virtual time ends the turn at the first trap. The
comparison uses the tree minimum minus the queue clock and the lag at
pick, under the queue lock. Other CPUs have independent clocks. An eligible
steal also limits the turn to 125 µs. The next pick uses the same policy
and `put_prev` charges the entire interval once at the thread's nice value.

CPU 0 checks the queues on admission and uses the work word for subsequent
changes. Secondaries also check for eligible peers at every return.
New wake posts always end the turn even inside the minimum. The
[wait bounds and model](../qualification/SYSCALL_RETURN.md#contested-turns)
distinguish a scheduling opportunity from actual service.

An ordinary native or Linux call runs through dispatch. A fresh completion
must encode a result for the same running thread, lease and CPU, with no
pending wait, deferral or intervening work. It releases gates, pins and
bindings. The hardware view expires before dispatch. Resuming the retained
activation issues a new view epoch, invalidating old observations. A shared
capture checks the canonical CPU slot, lease and epoch for both observers.
The final frame is borrowed while both observers have exclusive access.
Independent observations keep a private image and compare it on claim.
An unlocked loopback data call can use the result already published
under its socket pin after local delivery settles the network work.
The ordinary admission checks still apply. A wait arm posts work even
when the wait completes during dispatch.
Interrupts, ticks, faults, yield, exec, exit, stops, frozen traps and file
slices end the turn. A caught self-directed Linux `kill` on a sole running
leader and a validated signal return can keep the pick. The captured path
closes the activation and requires a new one. On x86_64 the backend can
instead spill resident FP state and deliver or restore on its pinned frame
under the signal gate. The same frame codec and entry checks apply. A
pending signal, wait or work post prevents direct admission. Other deliveries
use the normal pick path.

The backend itself can complete identity reads, monotonic clock reads,
private Linux futex wakes, private futex mismatches (including a
resident timeout for a sole caller), small scalar transfers on plain
pipes and Linux AF_UNIX stream socket pairs, immediately ready
[local socket transfers](network.md), eligible polls and a Linux positioned RAM read
of at most one page and one transfer chunk. See the
[cached ext4 return path](syscalls.md#other-linux-paths) for positioned
I/O and sync after the floating-point state is saved. A sole caller proves absence
of I/O continuations on first use in that backend invocation. Installing
one or creating a sibling requires leaving the invocation. A sole caller
can reuse its identity and lease proof across Linux identity, clock,
mask and empty-wake calls until a different operation or backend exit.
Each trap still checks the view and both stack edges. Each operation
checks its descriptor and user addresses. Local socket transfers, x86_64
signal frames and synchronous RAM reads also match the entered address
space's generation, slot and root and exclude active waits and deferrals.
Linux `rt_sigprocmask` can also complete here under the signal gate
when both masks block all queued signals. Exposing a signal, recovery
of user memory or contention on the gate moves the call to dispatch.
The last trap reaches the observers. An inaccessible buffer, a potentially
blocking operation or a broken pipe goes through normal dispatch. A wake
from a committed pipe or socket transfer can end a turn without replaying the I/O.
Each entry still opens and closes translation and RCU windows. See the
[producer inventory and model](../qualification/SYSCALL_RETURN.md).

The turn starts at the clock sample before housekeeping. Admission to
another entry stops at 2 ms, 256 entries or the earliest scheduler
deadline. CPU 0 also checks module, storage and network deadlines.
Child waits use the thread deadline tree. A missing or backwards sample ends the turn, as do 32 consecutive
samples without clock progress.
These are checks between calls. One call
or user interval can run longer, as can a single file chunk. A timer trap
always returns to the outer loop. Thus even an uninterrupted stream of
short calls gives CPU 0 regular passes for shutdown, hotplug, network
polling, storage, tasks, RCU, housekeeping and input. PC user entry
arms a [one-shot](interrupts.md#i386-and-x86_64) for a competitor or
service obligation. Pass-count diagnostics still count passes.

### Publication and return ordering

`smp::return_work[cpu]` is a coalescing word. CPU 0 resets before step admission, housekeeping and pick.
Secondaries reset before checking hotplug, bottom halves and run queues.
CPU 0's first repeat checks for peers, pending signals, events, bottom halves,
hotplug, display service, UDP readiness changes, ready tasks, RCU work,
storage polling, mapped writeback, audio drain, job signals, terminal
outboxes and timer reviews.
It samples module timers and storage and network deadlines. A nonempty UDP send
queue makes the network deadline immediate, or 10 ms ahead without NIC credit. A pending
shutdown stops every repeat. Each repeat checks a
fresh clock sample against the earliest limit. An active display lease
requires a pass between entries so poll sees serviced vblank events.
For a completed poll, epoll or event queue call CPU 0 can service the seat
after dispatch under a try-acquired kernel lock. The next trap ends that
turn. A resumed queue reader completing on its owner's CPU can make its
first user entry in the same step, like a resumed poll.
Subsequent decisions use time and entry bounds and a final word load.
Consumers still inspect each source under its own synchronization.

When CPU 0 parks its own poll or queue read, it publishes the deadline
and can enter the normal idle handshake directly. An earlier deadline
still interrupts an open idle window. A completion before the owner leaves
its CPU posts to the owner. Later completions enqueue the waiter normally.
Remote deadline changes retain their notification. No post is cleared on
the way to idle.

- Producers publish state first. Queue placement posts to the destination.
  A remote entry that CPU 0 can steal also posts to CPU 0 after both the
  queue and off-CPU mirrors are visible. Continuing a stopped process
  posts even if its entries never left their queues. Terminal outbox
  appends post before the signal drain. Affinity and priority changes, earlier deadlines,
  signal generation, deferred stops, display lease acquisition, IRQs
  (including a drain restoring pending work), events, timers, ready
  tasks, RCU requests, network updates, wall clock changes, pending storage
  polls, mapped file drains, audio drain, CPU timer changes, hotplug and
  shutdown invalidate CPU 0's decision. See the [publication sites and
  tests](../qualification/SYSCALL_RETURN.md#work-that-ends-a-turn).
- Stop, exit and freeze publish run flags and inspect owners under the
  same task lock as pick and vacate. A new owner sees the flag at pick,
  or the writer sees its owner and posts. A signal queued before reset
  is covered by the normal resume and signal gate checks. The active step
  stays published throughout. Shutdown closes admission before scanning
  active steps, paired with active-before-close-check, both sequentially
  consistent.
- On the SMP profiles (x86_64, aarch64 and rv64) reset and post are
  sequentially consistent exchanges. Each reads the preceding modification
  and carries earlier publications through overlapping posters. A post
  ordered before reset therefore happens before the source checks. A
  later post ordered before the final sequentially consistent load leaves
  the word set, since no reset intervenes. This excludes the store-buffering
  outcome in which both the source and notification are missed. That load
  admits the repeat. PC entry publishes a running owner with a final
  compare-exchange. Earlier posts keep the interval bounded. A later
  remote post kicks the owner, including when a deadline moves forward.
  The owner clears only its own running state on return. No producer waits
  on this word.
- A signal can also veto user entry after that admission. The backend
  checks the terminal outbox and a separate per-CPU signal post after
  opening the user window. A veto spills resident registers and preserves
  the completed result. A later remote sender kicks the running owner.
  The [signal gate and task lock](locking.md) order generation against
  picking or parking a recipient. The hosted `test_loop_cost.py --smp`
  model inserts posts through the return path and around sleep registration,
  then exercises a controlling PTY on a simulated secondary CPU.
- i386, arm32, rv32, loongarch64, mips, mips64 and ppc run one CPU.
  The check runs with interrupts masked. Local ordered 32-bit stores,
  a compiler barrier and an acquire load suffice without an atomic RMW.
  The hosted concurrent model selects the SMP protocol.
- Before halting, every CPU checks its own word. On SMP an atomic
  transition from clear to sleeping records the owner. An earlier post
  blocks sleep. The first later remote post kicks that CPU. Sources with
  a paired wake publish the word before their existing wake so a single
  event needs only one IPI. CPU 0 also publishes an idle window before
  sampling scheduler, module and network deadlines. An earlier deadline
  cancels that window even after the last timer check.
- Sleep retains separate paired fences. The scheduler publishes idle,
  fences and checks the queue. The waker pushes, fences and checks idle.
  Likewise a device waiter publishes the line, fences and checks pending,
  while a top half publishes pending, fences and checks waiting lines.
  Each pair rules out two stale reads. An IPI arriving before the halt
  remains pending. The address-space entry and shootdown handshake also
  runs on every entry.

The hosted loop model (`scripts/test_loop_cost.py`) injects one producer
at a time before the final load and at the handoffs from admission to
the mock backend. It checks that an earlier post vetoes admission and
a later one survives stack activation, capture, user accounting, space
publication and RCU entry. The latter allows the committed entry only.
The model uses separate scheduler, task and shutdown records where a
producer needs its own owner. It does not exercise hardware delivery.

See [the line-by-line audit and hosted counts](../qualification/ASTRA_LOOP_COST.md).

### File syscall continuations

A regular file transfer checks elapsed monotonic time after each full
chunk when more is requested. A chunk is normally 4 KiB. A non-append
scalar positioned transfer to an opted-in provider can use up to 64 KiB.
After about 2 ms the caller yields for
runnable work eligible here, a due deadline or service of a started
interrupt controller. This gives even a lone caller a service boundary.
The queue check consumes no entry or probe. One chunk can take longer.
The normal end of the step requeues the caller. A new pick continues its
saved cursor before another trap decode or return to user mode.

Each process allocation includes one request per thread slot with its original counted description,
arguments, vector descriptors, byte and vector progress, append decision
and any wait ticket. Buffer contents are copied a chunk at a time. A
sibling's close or dup2 cannot redirect the transfer. Conflicting writers
and users of the shared position queue in arrival order. Each waits on
the last older conflict and rechecks both claims on wake. Cancellation
removes the request and wakes its successors. The claims survive the
slice. The step unwinds the provider, user copy, descriptor binding and
all CPU locks before another pick.

A scalar positioned read of at most 4 KiB borrows the syscall's
description pin for its first turn while shutdown admission is open.
An immediate read publishes its thread slot and enters a per-process
reader count. This skips the slice clock sample and the owner list while
remaining visible to stop and exec. If it parks, it takes its own counted
reference before returning the original pin. A failed promotion cancels
the wait and unwinds the request.

Ownership, checkpoint and exec waits publish their deferred signal
class under the task lock at arm time. Both process and directed signals
can queue. Caught signals wait for syscall completion without a restart.
Deferred waiters cannot take a terminating default immediately. If they
are the only unmasked recipients in a running group, generation requests
group exit, subject to init protection. The owner rechecks pending defaults
when parking and before another slice. The settle pass revisits a
shared default if the last eligible peer exits or masks the signal.
A stop closes admission and removes queued claims. Active transfers return
their completed prefix before the stop report. A caller that only helped
another checkpoint drops its claims but keeps its arguments, description
and any reserved descriptor slot. On continuation it retries admission at
the tail.
Group retirement drops claims and references. While exec drains admitted
requests, fresh sibling calls park with their decoded arguments and retained
description or truncation target. If an `O_CREAT | O_TRUNC` target is
missing, the open saves the pathname and starting directory. Creation and
descriptor publication wait for admission. Parked calls stay outside the
ownership queue and exec skips them on every retry. The quiescer reopens
admission on drain completion or cancellation.

A captured ext4 write can also suspend inside a chunk. It keeps both
claims and the resolved append offset. On resume the thread finishes the
pending checkpoint before staging more input. A successful checkpoint
advances the saved prefix and any sequential offset exactly once, even
if another checkpoint fails before the caller resumes or exits. Failure
of the pending chunk returns the earlier prefix or EIO. A call that joined another
checkpoint keeps its claims and goes on with the refused chunk after that
generation. Another caller's commit never shortens a read or a write.
An unmapped fsync can share an already active explicit barrier on its
mount. Other sync calls retry after admission. Captured sync calls
participate in stop admission without claiming a file position or excluding
writers. A stop waits for an active checkpoint to finish even on a mount
without housekeeping. Any caller can still help the mount finish it.

A captured truncate that starts its own checkpoint keeps the writer claim
until the mount finishes all steps. On success, path truncate releases its
node and `O_TRUNC` publishes its reserved descriptor. Neither repeats the
size change. Group exit drains the checkpoint and cancels an unpublished
slot before dropping the description.

When a provider arms an ordinary wait before moving any bytes, the request releases
its claims. On wake it rechecks admission and reacquires the claims.
A `writev` that staged input before this wait retries from byte zero of
the saved vectors.
Shutdown counts a published word per slot through final reference release
or transfer to a range waiter. Detailed wait accounting runs only after
admission closes and runtime steps have drained.
[Durable checkpoints](ext4-storage.md#split-checkpoints-on-a-durable-mount)
use the same thread record. `scripts/test_split_file_io.py` exercises these
paths in a hosted model.

### Task locks and placement (smp-scaling WP4a)

Every thread transition runs under its process slot's `task` lock (rank 52),
with or without the big kernel lock; the queue lock nests above it. Each TCB's
`on_cpu` and `queued_cpu` have atomic mirrors in its process slot, and the slot
mirrors the stop flag (`run_flags`) and the process affinity mask; they are
stored with the TCB field under the task lock. Stealing and group
quiescence checks can read the mirrors without that lock. A write without the task lock counts `queue_asserts`.

A process stores only its lifecycle (created, live, zombie, exited);
`state()` is `derived_state()`: running, runnable or blocked as its live
threads are. No thread transition rewrites a process state. Both derived
state and the live thread count use the process slot's `task` lock,
including singleton checks at syscall entry, continuation dispatch and
credential changes. Teardown reads that group's placement mirrors, refuses a
group another CPU still runs and vacates only its own CPU slot. Other CPUs
can change their caller records while the kernel lock is held.

Transitions queue a `user_process` thread whenever it may run and is neither
on a CPU nor queued (`enqueue_locked`, spec 4.2): completion of a parked wait
(`complete_wait`), `put_prev`, clone (`install_thread`), `set_runnable`
(spawn, fork, init), `continue_process`, exec (the leader takes the exec
caller's CPU slot, also when it was parked or had exited and a sibling
called exec, and that CPU's `put_prev` queues it: picks take no kernel lock,
so a leader queued inside exec could start elsewhere first; only an exec
without a CPU of the process, a kernel claimer's, queues it), the probe of
an interruptible wait and the repair audit. `kernel_thread` records are never queued this way; the
kernel tick keeps dispatching them through its policy. A thread may run when
it is runnable, or blocked with `probe` set (a pending signal may interrupt
its wait), its process is live, not stopped and not frozen; a thread of a
process with a pending exit may run in any state, stopped or not, unless
its group is frozen (see group transitions below). After the unlock the waker
fences and wakes the chosen CPU with a reschedule IPI if that CPU published
itself idle.

When Linux `rt_sigaction` changes a non-interrupting disposition to an
interrupting one, the signal gate also covers a fresh probe of eligible
waits. A shared occurrence retained for a blocked thread can now interrupt
an unmasked sibling. The probe follows the committed action even if copying
the previous action back to the caller fails.

- `pick(cpu)` takes the next entry from the CPU's own queue (bounded by the
  count it found plus one), then steals the oldest entry another online queue
  holds for this CPU, try-locking victims in order of length; the steal
  predicate loads only the slot mirrors. Each entry is validated under its
  task lock against the queue it came from: a stale entry (slot reused) or a
  superseded one (the thread names another queue) is dropped and leaves the
  field alone; one the affinity no longer admits is queued again where it may
  run. A runnable thread becomes running; a probed one stays blocked until its
  resume completes the wait (`resume_current`). Pick fills the `CpuSlot` and
  takes the slot pin of spec 3.2 (b). The owner consumes a probe only when
  it starts the recheck. Giving up the pick before then preserves the probe,
  even when a failed exec thaws a wait whose deadline already expired.
  A single-threaded pipe or UNIX stream recheck can consume its probe under
  the signal gate alone. A retry that needs the kernel lock leaves the
  probe for the locked path, including across a job-control stop.
  Periodic audits are a safety net. Expiry and thaw need no audit pass.
  A thread waking a local parked pipe, UNIX stream, TCP or UDP peer can
  hand it the next pick if the waker parks. The queue remembers one
  node under its existing lock. Removal and stealing clear that hint.
  Refill priority and the fair granule still apply, and competing entries
  cannot be bypassed on two consecutive handoffs. The peer still passes
  the regular task, affinity, stop and slot checks.
- `put_prev(cpu)` (and `vacate_cpu_slot`, which `activate(0)`, exit and exec
  use) turns a running thread back to runnable, queues it if
  it may run, drops the CPU-slot pin and releases `on_cpu` last.
- `enter_idle(cpu)` is the idle side of the handshake: it publishes the CPU
  idle, fences and loads the queue counts. `halt` when every queue is empty;
  `own_work` (the flag is cleared) when its own queue holds entries;
  `steal_hint` when only other queues do, so the caller may try one more steal
  and then halts with the flag published. A push to its own queue after the
  fence sees the flag and wakes it.
- A remote push that sees a user entry or a running advertisement requests
  rescheduling too. A fresh queue post ends the current turn. The owner
  uses normal pick policy at the trap. PC CPUs retry unacknowledged wake
  reasons before waiting or entering user mode. A retry sends the hardware
  interrupt without setting the reason again.
- `set_online_cpus`, `configure_cpus`, `offline_cpu(cpu)` and `online_cpu(cpu)`
  keep each queue's closed flag equal to "the CPU is offline". A CPU that
  leaves the online set has its queue closed and popped, and every live entry
  placed again on an online queue (stale entries are dropped), so no thread is
  lost or queued twice. `online_cpu` reopens the queue.
- Placement (`select_cpu`/`select_from`) prefers the last CPU while it is
  online and allowed, then the allowed online CPU with the shortest queue
  (idle first, then lowest id on a tie), and otherwise CPU 0, never an offline CPU. CPU 0 runs
  such an entry only when the affinity names no configured CPU. A push a
  closed queue refuses tries the next allowed CPU.
- A woken thread whose last CPU is busy goes to an allowed CPU that reads
  idle and has an empty queue (`spare_cpu`), if there is one. This reads the
  idle flags, which share a cache line, and only the queue counts of idle
  CPUs. A thread put back after a slice, an entry placed again and an IPC
  handoff on the waker's CPU keep their CPU.
- `audit_queues()`, run by CPU 0 every 256th step in debug and release
  kernels (spec 4.10), visits every live user process under `task_table` and
  then its `task` lock. A thread that may run but is neither on a CPU nor
  queued (orphan_runnable), or is blocked without a pending wait
  (stuck_completed), is made runnable and queued; each repair counts
  `audit_repairs` (OK_SMP_AUDIT), which the gates require to stay 0.
  The signal audit checks pending signals with timeout selection disabled.
  A parked timed wait behind the expiry budget remains for the deadline
  service and does not count as a repair.
- The poll audit (spec 4.10): every fourth queue audit, `probe_poll_waiters()`
  probes and queues every parked poll. At its pick, `audit_probed_poll`
  (src/user/runtime/wait.cpp) first resolves the owner's poll object, then
  checks its exact ticket, reason and key together under the task lock.
  Sleep and relative-lock admission use the same task-locked snapshot
  through classification. A completed channel can identify a continuation
  but cannot authorize another park. Probes, channel links, deadline arms
  and futex moves require a live process and thread with the exact pending
  ticket under the task lock. A failed readiness probe keeps the ticket
  pending for a wake or a later probe without charging a lost wake. When a poll is ready while its ticket is still
  pending, the audit distinguishes these cases.
  - When only timerfds report readiness and the poll deadline is due, the
    owner completes a timer wake. This includes nested epoll reports. A
    simultaneous channel report still goes through the wake audit.
  - **A wake is still owed:** the audit defers. A producer commits a
    channel's condition under the condition's lock and wakes the channel
    after it (spec 4.3 A2). In between, readiness is visible but its wake
    has not run. So that producer marks the channel in `OwedWakes`
    (include/ok/sched/owed_wakes.hpp, eight one-word slots per CPU) before it
    releases the lock, and `OwedWakeBatch` settles the mark after its
    `wake_waiters` returned. UDP and TCP sockets use their `changed` flags
    instead; those are read under the network service gate. While a channel
    of the poll is owed a wake, the poll stays parked like an unready one.
    Then either that wake completes it, or a later probe finds it still
    pending once the mark settled.
  - **No wake is owed:** the readiness came from a producer whose wake has
    already returned without completing this wait. That is a lost wake. The
    audit completes the poll and counts `poll_audit_ready` if its own
    completion is the one that ended the wait. The gates require that
    counter to be 0.
  - **Coverage:** the marking sites are the pipe and UNIX stream transfers,
    the last close of a pipe end or PTY endpoint, a UNIX connect onto a
    listener, the PTY transfers, a slave open, the outbox drain and a lost
    console authority. Wakes issued while still holding the tty lock (console
    input, termios changes, flushes) have no window and need no mark.
    The last member leaving a [process job](process-jobs.md) marks its
    job-empty channel under the task table lock and wakes after release.
    For [child events](process-resources.md#native-child-events), exit holds
    the kernel lock through adoption and the any-child wake. The poll audit
    takes the same lock, so it cannot observe a pending wake in between.
    A child-event recheck keeps the original absolute poll timeout. As
    with epoll, an earlier watched timer can request a retry on that ticket.
- Completed waits are counted per CPU and per source (`wakes()` sums them).
- The explicit `enqueue_thread`, `dequeue_thread`, `mark_on_cpu` and
  `clear_on_cpu` remain for the hosted models; they take the same task
  locks.

[Process jobs](process-jobs.md) use the same fork publication lock as
group signals. Membership follows a process across exec and reparenting.
Housekeeping services up to eight recipients per pass, including while
other work is idle. SIGKILL seals admission before scheduling any exits.

Group transitions (spec 4.8, `src/sched/group_transition.inc`,
`include/ok/sched/group_quiesce.hpp`): exec and exit_group claim their
process under its task lock (`claim_transition`). The claim sets the
`frozen` run flag, so pick and `enqueue_locked` refuse every other thread of
the group, drops their queue entries and names the CPUs that still run one.
`quiesce_group` then kicks those CPUs and, holding no spin lock and with the
kernel lock released, waits until every sibling's `on_cpu` mirror reads
`no_cpu`; each 2 s of waiting counts `quiesce_timeouts` and kicks again. A
second exec gets `exec_held` and returns to the boundary; an exit wanted
while an exec runs sets `pending_exit` (exit beats exec at the exec's
commit check, `exec_superseded`). A failed exec thaws the group
(`unfreeze`). A CPU that claims for no thread of the group (its kernel
loop, boot) claims as `kernel_claimer(cpu)`, an
identity above every task id, so two such claims never take each other's
for their own. An exit claim taken while `pending_exit` is recorded returns
that status (`GroupClaim::owed`): a kill accepted first decides how the
group exits. A kill never waits: `request_group_exit` sets `pending_exit`
with its status, probes and queues the parked threads and returns the CPUs
to kick. The group's next picked thread exits it.

A group stop that wins the signal gate before native fork dispatch leaves
the call pending without building a child, even while a file writer is
settling its last slice before the stop report. SIGCONT makes the caller
eligible to retry from its saved frame. Linux vfork and process-form clone
use this same path, including the child stack supplied to CLONE_VFORK.
A vfork borrower suspends the lender until exec commits or the child exits.
A [copied child](process-resources.md) blocks only the caller. A copy
that runs short of memory or would populate a shared reservation gets
one bounded attempt to freeze the group and borrow instead. A timeout
on a shared reservation permits a final copy with common backing.
The caller rechecks stops after the freeze wait before publication. Dispatch
checks the matching child PID even on explicit activation. Release queues
an off-CPU caller when otherwise eligible.
For Linux callers, an unblocked queued default stop also prevents child
creation. The caller returns to normal signal delivery in queue order with
a restart at the captured syscall instruction, or EINTR without a qualified
instruction.
A thread clone stays in the same process and shares its stop flag.

Fork builds an embryo outside the visible slot index. Only the builder under
the kernel lock uses `staged_fork`. Native
mappings, module references, entry stack and signal state are ready before
`publish_fork`, the common commit for immediate and staged forks. Under
the task table it checks the parent's pending exit under its task lock,
drops that lock, links the child and publishes its runnable identity with
the current group and session. The child is queued under its own task lock.
Rollback releases native resources and discards the embryo without an
exit, parent notification or wait.

No thread joins a group with a pending exit or a transition. A syscall a
frozen thread trapped stays pending with
`syscall_deferred` (and its MIPS delay-slot exclusion in
`syscall_delay_slot`), and its dispatch after a thaw is that trap's.
Immediate TCP and Linux UDP captures are revalidated before their dispatch
count changes. A stale capture completes with EBADF.
`stopped_processes()` scans the slots' stop flags.

The native step uses the queues on every profile, UP and `-smp 1` included
(queue 0 only on one CPU), in the order above; the earlier `(pid,
tid)` scan and its `legacy_select` A/B option are gone (smp-scaling WP6).

`python3 -B scripts/test_run_queues.py --sanitize` is the hosted queue model
(`OK_RUN_QUEUES scope=model`); `scripts/test_scheduler_waits.py` models the
queue-path transitions, probes, the idle check and the repair audit; and
`scripts/test_wait_park_race.py` races park against complete, steal against
re-enqueue and idle against a push on host threads with the real locks
(`OK_WAIT_PARK_RACE scope=model`). Host threads stand in for CPUs; none of
these is AP start, IPI or hardware SMP evidence.

## Locking

The scheduler's state is split across the locks of [locking](locking.md):

| State | Lock |
| --- | --- |
| Slot allocation, ids, lineage, group enumeration, snapshots, the audit | `task_table` (46) |
| A process's dynamic state and up to 32 TCBs: run state, `on_cpu`, `queued_cpu`, probe, frozen, pending exit, affinity | that slot's `task` (52) |
| One CPU's run queue | its `run_queue` (56) |
| Wait channels | `wait_hash` (50), 64 buckets, two entries per thread, 256 shared entries and additional pages for wide polls |
| Deadlines | `deadline` (54) for thread waits and expiry, `timer_queue` (55) for partitioned process timer trees |
| The broken-affinity ring | `affinity_report` (86) |
| The online mask | an atomic word with one writer, CPU 0 |
| Descriptions, pipes, terminals | `ofd_table` (32), `pipe` (34), `tty` (36) |

Pipe and socket channel wakes publish the reverse-index notification and
edge serial before consulting the bucket's claim count. An empty bucket
needs no batch detach. The bucket lock serializes count changes. A waiter
either links under the condition lock or links before checking readiness.
Collisions and detached claims keep the locked probe enabled.

All providers read and change shared open-description reference counts
under `ofd_table`. A pin keeps the description alive across slot replacement.
It does not serialize count reads. Retained POSIX and PTY operations use
`referenced_description` before taking the pipe or terminal lock.
File open finishes the pending description under `ofd_table` before
publishing the descriptor. It preserves the existing references and
provider holds. A failed first retain discards the unused entry under
the same lock.
TCP open rollback checks ownership and the zero count in the same hold
before discarding an unpublished description.

Only the last reference outside UNIX queues can strand queued rights.
That release requests collection when rights are in flight. The collector
claims the scan under `ofd_table` and clears its active flag in the same
hold as the final empty scan. Detached references are released outside
the lock before a fresh scan.

`pick`, `put_prev`, `complete_wait`, the probe and stop/continue take no
kernel lock. These entry points still require it (`check_bkl`), which is why
fork, clone, exec, exit and wait still dispatch under the lock:

- `create_process`, `create_user_process`, `create_thread` and the other
  creators;
- `fork_process`, `replace_image`, `finish_process` and `exit_thread`;
- `reap_process`.

Their lineage writes also hold the task table, so the free readers
(getppid, getpgid, getsid, kill's lookups) see a consistent tree. For getpgid
and getsid, a PID miss falls back to a live nonleader TID search. The
reader keeps the table and takes one candidate's task lock at a time
so retirement cannot change the slots during that check.

### Child wait channels

The scheduler hashes the parent's PID together with the child selector
(specific PID, any child or process group). Exit, stop and continue wake
matching waiters of that parent. A group change by setpgid or setsid
wakes the parent's old group channel to recheck eligibility and the new
one if the child carries an exit, stop or continue report. Unchanged
membership leaves both channels alone. Explicit reparenting checks the
destination's lifecycle and ancestry under the task table. A departed
destination, the source itself and its descendants are rejected before
links or waits change. PID zero still detaches children. A successful
transfer wakes the former parent's matching waiters to recheck eligibility. Both explicit transfer
and adoption by init notify the new parent of a departed child or a
pending stop or continue report. This check uses the stored lifecycle
without scanning live threads. Native adoption and completion use the
same lifecycle checks. Under the kernel and signal gates they validate
the named parent thread or select the lowest live native TID under
that process's task lock. The waiting thread retains its original
selector for restart and status checks. A second waiter in the same parent
may need to recheck after a sibling consumes the report.

### Pending wait indexes

A running owner uses its entry-stack slot to find its continuation.
Only fixtures without a lease use an identity search. A published UDP
membership bit can veto fast I/O. Resolving a receive still requires the
network gate, owner identity, object generation and wait ticket.

Housekeeping consumes coalesced review bits. Cancellation, replacement of
a cancelled ticket and owner retirement request cleanup of the poll, pipe,
PTY and child indexes.
Stream close requests a poll review. UDP close and a nonblocking flag
change request a receive review. Ordinary readiness follows its channel,
device notification or deadline. The periodic lost-wake audit remains
independent. For a requested walk, housekeeping first checks live object
counts under the pool lock. A walk of the shared
pipe continuation table can skip it when both read and write pools are
empty. A pass over a single kind checks just that pool. UDP scans use
per-personality receive counts under the network gate, including reservations
across allocation callbacks. Each index tracks
published waits in a bitmap so a single pending call visits only its own
lease. Writers serialize bit updates. Readers still check the identity
and ticket before acting.
UDP change notifications still run for poll listeners.

TCP and UDP queues check scheduler tickets under the task lock. They retain
no pointer to a scheduler registration across passes. The TCP completion
claim returns the winner under that lock, so a signal racing a packet
cannot replace the winner or release its description twice. A stream
deadline requests a probe so the link pass checks readiness first.

## Task indexes

Thread handles, wait tickets, detached wakes and deadline keys use 32-bit
slot indexes. The all-ones thread index denotes an external registration.
Process slots have their own 16-bit sentinel. Timer keys follow all thread
keys. Neither index determines the width of the CPU affinity mask.

A shared PID and TID hash index stores logical slots. The leader keeps its
PID through final unpin. Embryos reserve space before publication. Reuse
unlinks the previous identities, and readers validate the slot under its
task lock. The directory writer is a leaf lock. Process iteration skips
empty groups of 32 slots. Each PCB tracks live and recorded threads
separately, including an exited leader until exec or reap.

Ordinary syscall routing checks the caller's lease for PTY, poll, child,
UDP and VFS state. Linux UDP membership follows that same lease slot.

## Active queues and deadlines

Each queued thread supplies its own AVL node. The tree preserves insertion
order and tracks the minimum virtual position in each subtree. Local picks
take the oldest thread within the fairness granule in logarithmic time.
Steals consider only queued work and apply the destination's affinity rules.
Each thread owns two channel entries in its control block. Additional
poll watches borrow shared slots, then charged pages returned on owner
unlink. Exhausting link storage fails a wide poll with ENOMEM.
[Epoll waits](desktop-abi.md#page-pressure) keep partial links and use
the same periodic readiness check as sources without a channel.

Arming a wait sets `deadline_armed` under the task lock. A clear bit lets
completion skip the deadline lock. Expiry can leave the bit set until
completion or teardown, which checks the tree and clears the bit.
The scheduler publishes the minimum only when its value changes.
Deadline service detaches up to 32 keys per lock hold and 256 per pass.
`SchedulerState::expire_batch` alternates due threads with process
timers. It rotates the first timer queue and takes the oldest eligible
entry within each tree. Process slot modulo queue count selects one
of 16 queues on shared SMP builds or the single queue on UP builds.
Reinserted timers join the tail even at deadline zero. The pre-lock pass expires only thread
tickets, leaving all timer slots for the locked pass. The signal gate
serializes one-shot reviews of charged CPU slices and clock changes.
After accounting a slice, a secondary uses a held or immediately
available kernel lock to review that process's timers. Otherwise it
hands the review to CPU 0. The first remote handoff wakes CPU 0 and
prevents it from idling until service. Other idle secondaries can sleep.
Interval timers share the process key with a
one-millisecond retry for owed signals. Queued signals do not keep the
idle CPU awake.
Before resolving a picked wait, the owner checks its process timer key
under the signal gate.
A due key runs just that process’s interval and POSIX timers. A timed signal
wait uses the same sample, so a matching signal wins at the deadline even
when earlier insertions used up the housekeeping budget.

Orphan reaping visits only departed parentless slots other than init.
Exit, reparenting and autoreap detach update the bitmap. A failed reap
remains pending until the slot is successfully retired.

Signal generation and parking mark process slots for stop and fatal
decisions. A blocked recipient can need another review when an eligible
peer changes its mask or exits. Terminal parks have a separate bitmap.
The idle check visits registered signal waits only. The periodic queue
and signal audits still examine all live owners.

## Load samples

`service_deadlines` calls `SchedulerState::sample_load`. Five-second
samples of runnable user threads feed [procfs](procfs.md). A task
waiting for disk I/O adds no separate load.

## Admission

The 1,024 process slots each name 32 thread slots. That gives 32,768
thread indexes and 33,792 deadline keys including one per process.
The native runtime has a separate limit of 8,192 entry stack leases.
These are ceilings. Allocation can fail earlier.

A kernel caller can set a lower limit for forks by nonzero real UID with
`set_uid_process_limit`. The default equals the process ceiling. Hidden
forks, zombies and pinned reaps count until discard or final release. A
real UID change moves the charge. A refused fork reports `would_block`.
Administrative creation and UID changes can cross the configured limit.
These charges are independent of descriptor and mapping limits.

Each pipe direction, child wait, PTY, native and Linux UDP receive, poll
and futex pool admits 8,192 objects, subject to physical memory. Futex
requeue chains candidates under the bucket locks, so the exported 1,024
waiter guarantee does not cap the number of live waits or transfers.
The hosted `test_native_wait_ownership.py --storage` model checks that the
302 owners of a child-wait chain fit within 64 MiB. Its x86_64 frame pool
has 96 MiB so the signal audit can leave one waiter due after two full
expiry batches. The model then checks cleanup and reuse after exhaustion.
Firmware reservations and other consumers reduce the space available
on a guest.

## Native entry storage

The native runtime acquires a charged supervisor run per lease. It contains
16 usable stack pages, two mapped canary pages and the owner's runtime
fields. A separate page charge covers stable registry records and wait
publication words in batches. Those pages remain at the high-water mark
because retired views and lock-free scans can still name them. Inactive
release scrubs the entire run outside the lock. While another lease is live,
the pool keeps at most one scrubbed run for reuse with a fresh generation,
canaries and owner fields. The last release returns both runs. A damaged
lease stays quarantined. Backing bytes include the spare and registry pages.
Sparse owner iteration skips empty groups of 32 slots. Wait scans visit
only leased records, even after a larger workload drains. Thread exit and
exec cancel waits before returning their leases.

The registry accepts up to 8,192 leases, subject to available contiguous
frames. The run allocator leaves 32 frames for kernel progress. Stack
charges are independent of the user and VM object quotas. Hosted flat
fixtures remain bounded and exercise synthetic owners without a native
lease. The charged-run model uses real frame bookkeeping over host RAM.

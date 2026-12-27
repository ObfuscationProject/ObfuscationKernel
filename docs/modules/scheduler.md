# Process Scheduling

`ok::sched::Scheduler` is the build-time alias
`BasicScheduler<RoundRobinPolicy>`. `SchedulerPolicy` is a C++ concept requiring
`pick_next(processes, current_pid, cpu) -> Result<ProcessId>`. Alternative
algorithms instantiate `BasicScheduler<OtherPolicy>`; they do not inherit a
virtual interface. Each scheduler owns its policy by value. `set_policy()`
replaces policy state of the same concrete type, without switching algorithms
through a runtime base pointer. The default policy is priority-aware and keeps
round-robin fairness among equal-priority runnable processes.

`SchedulerState` provides nonvirtual process/thread storage and shared dispatch
bookkeeping. The template directly invokes its concrete policy and then this
shared mechanism, avoiding both a vtable call in task selection and duplicated
storage code for each policy. These remain scheduling **models**: selecting a
PID/TID does not restore CPU registers, change stacks, or switch address spaces.
`SchedulerState` also owns the console and PTY terminals, the terminal
namespace and the per-process stop/continue overlay; see the
[terminal contract](tty.md).

`SchedulingMode` currently records the requested scheduling model; it does not
enable a hardware scheduling mechanism:

- `cooperative`: explicit yield-only scheduling.
- `round_robin`: baseline global round-robin dispatch.
- `per_cpu_round_robin`: SMP-aware current-process tracking per CPU.

The baseline creates an idle process during boot, adds one idle thread per
configured CPU, and marks it runnable. The kernel tick walks every online CPU and
calls `schedule_next_on_cpu(cpu)`, so per-CPU records advance their current
PID/TID and dispatch counters in the same execution thread. This does not start
secondary processors. Process records carry priority, CPU affinity,
dispatch counters, last CPU, and per-thread dispatch accounting.
`Scheduler::create_thread()` adds additional runnable threads to an existing
process, and `current_tid(cpu)` exposes the selected thread on each CPU. CPU
accounting is owned by the scheduler rather than by `top`: idle and passive
kernel daemon records are sampled for scheduling state but are not counted as
busy work. `cpu_stats(cpu)`, `cpu_usage_percent(cpu)`, and
`process_usage_percent(pid)` provide the fixed-capacity accounting used by the
kernel task manager.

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
stateful policy, priority/affinity, copied policy ownership, invalid CPU IDs,
and compile-time rejection of a policy with an incompatible signature. These
tests are not hardware preemption or SMP evidence.

## Task storage

Processes and threads live in fixed slots (`include/ok/sched/task_table.hpp`,
smp-scaling WP2). Nothing moves or compacts, so a PCB or TCB pointer stays
valid memory for the scheduler's lifetime; what it names is checked by id.

- 64 `ProcessSlot`s. Each holds the slot's `task` lock, the `pid` and
  `lifecycle` words that any CPU may load (free, embryo, live, exiting, zombie,
  reaped), a pin count, the per-thread affinity words (`thread_affinity`, the
  sched_setaffinity masks) and the PCB. Allocation walks forward from the last
  allocated slot, so slot order follows creation order until it wraps. It
  claims a slot (embryo), builds the PCB in place and publishes the pid,
  holding `task_table` and then the slot's `task` lock (`claim_free_slot`,
  `publish_slot` and `release_slot`, which the task-table model drives as
  well). A free slot that still counts a pin is never claimed; it counts
  `pin_asserts`. `find(pid)` scans the 64 pid words under the kernel lock
  or the task table (`check_lookup`); any other caller uses `pin(pid)`. `processes()` is a range over the
  [live, zombie] slots in slot order, and the `SchedulerPolicy` concept takes
  that range.
- `ProcessPin` (`SchedulerState::pin(pid)`) holds a [live, zombie] slot. Reap
  marks the slot reaped and frees it at once when no pin is held; otherwise
  the last unpin frees it. A reaped slot is invisible to lookups but keeps
  its pid and PCB. Reap does not refuse while UNIX receives or descriptor
  reservations are prepared elsewhere, because no other record moves.
- Each PCB has eight TCB slots; slot 0 is the group leader (tid == pid).
  `slot_state` is free, embryo (reserved, unused until clone prepares in
  place), live or exited. `live_threads()` yields live slots,
  `thread_records()` live and exited ones, `leader()` slot 0 whatever its
  state, `main_thread()` the leader while it lives and else the lowest live
  slot. Thread exit keeps an exited record; a later clone reuses the first
  exited record that holds nothing, and exec clears every sibling slot.
- `ThreadHandle{index = slot * 8 + thread, tid}` names a thread while that
  slot holds that tid (`thread_at`). `WaitTicket` carries the same index, so
  `complete_wait` finds its waiter without a search; a ticket armed outside
  `register_current_wait` (no index) is still found by its identities.
  Detached channel and deadline batches carry the PID as well as the slot,
  TID and low 32 bits of the wait generation. Under the task lock, lookup
  checks that the slot is live and still names that PID before reading the
  PCB. Completion and probing repeat the check after reacquiring the lock.
  Signal interruption distinguishes a matching completion from a stale
  ticket under the task lock. See [locking](locking.md).
- A pipe or UNIX stream waiter links its ticket before checking the ring
  under the pipe lock. It drops that lock before completing a ready ticket.
  A wake records the bucket's last insertion sequence with its first
  batch. Later batches stop at that cutoff, leaving new and rearmed
  waiters for another wake. Completion runs outside the bucket lock.
  Exit and exec retire a waiter's queue membership and reset its wait under
  the task lock, so a racing completion cannot leave a retired slot queued.
- A step with due deadlines can expire thread tickets under the signal
  gate before taking the kernel lock. It puts due process keys back for
  the serialized timer service, including when the housekeeping turn is
  busy. CPU 0 still takes the kernel lock for the other sweeps.
- Each CPU has a `CpuSlot`: pid, tid, PCB and TCB pointers and its dispatch
  counters, written by `occupy_cpu`/`vacate_cpu_slot`; occupying a CPU takes a
  pin on the process slot that vacating it drops. The POSIX service reads
  its caller from there (or from an explicit per-CPU binding,
  `bind_cpu_caller`), never by searching the table.

Model tests: `scripts/test_task_table.py` (slot lifecycle, pins, ranges; a
host-thread race of pins against reap and reallocation with the real lock)
and `scripts/test_thread_lifecycle.py` (stale handles and tickets after slot
reuse, pins against reap, exited-slot iteration).

## Per-CPU run queues

`SchedulerState` owns one `CpuRunQueue` per CPU (`include/ok/sched/run_queue.hpp`):
a bounded queue of `ThreadHandle{index, tid}` entries, never PCB/TCB addresses
(see Task storage above). Each queue has its own `run_queue` lock (rank 56, a
`RankedSpinLock` on every profile so that the exported layout is one),
selected at build time through `SchedulerRunQueue` and constrained by the
`RunQueue` concept; every queue operation takes only that lock, so no path
holds two queue locks. A queue keeps an atomic mirror of its entry count,
which idle checks and victim choice load without the lock, and a `closed`
flag: the queue of an offline CPU refuses pushes.

### Time fairness

Under contention each trap ends a turn. Plain FIFO would give a computing
thread a 10 ms quantum for each short call or fault of a peer. The queues
share CPU time. Each has a virtual clock that advances by the time its CPU
gives to threads, divided among those waiting; a thread's `fair_lag_ns` grows
by the time it runs (system calls and device waits inside them included) and
shrinks while it sleeps. `pop` takes the thread furthest behind; threads within
`fair_granule_ns` (2 ms) of it run in FIFO order, so short calls alternate. A
sleeper is at most `fair_credit_ns` (5 ms) behind the clock when it wakes, and
no single call puts a thread more than `fair_debt_ns` (250 ms) ahead. New
threads and forked children start at their creator's lag. An entry's position
does not move while it waits and the clock reaches it after a bounded amount of
others' work, so no thread that spins, sleeps and wakes, or forks starves
another. A steal takes the entry the victim would run next and carries its lag
over. Without an accounting clock (the hosted models) the order is plain FIFO.
There is no weight or priority: `priority` still orders kernel records only.

### Bounded return on CPU 0

Only the unlocked CPU 0 kernel loop can keep a picked thread across
completed syscalls. The public single step, secondary CPUs and forced
kernel-lock builds still yield at the first trap. The first repeat requires
an empty local queue and no eligible steal. Any competitor ends the turn,
even inside the FIFO granule. The next pick uses the same policy and the
entire occupied interval is debited once at `put_prev`. A CPU with work
pinned elsewhere can still repeat.

A fresh syscall must complete, encode its result and keep the same active
thread and slot. Yield and affinity, signal operations, locked process
operations, unclassified calls, delay-slot exclusions and continuations take
the full boundary. A wait arm also ends the turn, even if already satisfied.
Interrupts, ticks, faults and file slices keep their old exits. Each repeat
drops dispatch gates, pins and bindings, keeps the slot pin and active step,
takes a fresh entry-stack lease and repeats the ABI, address-space, user
accounting and RCU transitions. A frozen trap still defers before dispatch.

The turn starts at the clock sample before housekeeping. Admission to
another entry stops at 2 ms, at 32 entries even on a stalled clock, or at
the earlier of the scheduler and kernel task deadlines. A missing or
backwards sample ends the turn. These are checks between calls. One call
or user interval can run longer, as can a single file chunk. A timer trap
always returns to the outer loop. Thus even an uninterrupted stream of
short calls gives CPU 0 regular passes for shutdown, hotplug, network
polling, storage, tasks, RCU, housekeeping and input within the usual
10 ms tick. Pass-count diagnostics still count passes.

### Publication and return ordering

`smp::return_work[cpu]` is a coalescing word. Only CPU 0 currently uses
it to repeat. It resets once before checking step admission, housekeeping
and pick. The first repeat also looks for pre-existing peers, pending
signals, events, bottom halves, hotplug, display service, ready tasks
and RCU work. It samples the module timer. An active display lease
requires a pass between entries so poll sees serviced vblank events.
Subsequent decisions use time and entry bounds and a final word load.
The word neither consumes the source nor replaces its lock, notification
or wake IPI.

- Producers publish state first. Queue placement posts to the destination.
  A remote entry that CPU 0 can steal also posts to CPU 0 after both the
  queue and off-CPU mirrors are visible. Continuing a stopped process
  posts even if its entries never left their queues. Terminal outbox
  appends post before the signal drain. Affinity changes, earlier deadlines,
  signal generation, deferred stops, display lease acquisition, IRQs
  (including a drain restoring pending work), events, timers, ready
  tasks, RCU requests, hotplug and shutdown invalidate CPU 0's decision.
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
  commits the return. A post ordered after it belongs to the next trap,
  with the existing kicks for running CPUs. No producer waits on this word.
- i386, arm32, rv32, loongarch64, mips, mips64 and ppc run one CPU.
  The check runs with interrupts masked. Local ordered 32-bit stores,
  a compiler barrier and an acquire load suffice without an atomic RMW.
  The hosted concurrent model selects the SMP protocol.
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
4 KiB chunk when more is requested. After about 2 ms it yields for
runnable work eligible here, a due deadline or service of a started
interrupt controller. This gives even a lone caller a service boundary.
The queue check consumes no entry or probe. One chunk can take longer.
The normal end of the step requeues the caller. A new pick continues its
saved cursor before another trap decode or return to user mode.

Each thread slot has one request with its original counted description,
arguments, vector descriptors, byte and vector progress, append decision
and any wait ticket. Buffer contents are copied a chunk at a time. A
sibling's close or dup2 cannot redirect the transfer. Conflicting writers
and users of the shared position queue in arrival order. Each waits on
the last older conflict and rechecks both claims on wake. Cancellation
removes the request and wakes its successors. The claims survive the
slice. The step unwinds the provider, user copy, descriptor binding and
all CPU locks before another pick.

Ownership, checkpoint and exec waits publish their deferred signal
class under the task lock at arm time. Both process and directed signals
can queue. Caught signals wait for syscall completion without a restart.
Deferred waiters cannot take a terminating default immediately. If they
are the only unmasked recipients in a running group, generation requests
group exit, subject to init protection. The owner rechecks pending defaults
when parking and before another slice. The settle pass revisits a
shared default if the last eligible peer exits or masks the signal.
A stop closes admission and removes queued claims. Active transfers settle the completed prefix
before the stop report. A continued contender rejoins at the tail.
Group retirement drops claims and references. While exec drains admitted
requests, fresh sibling calls park with their decoded arguments and retained
description or truncation target. If an `O_CREAT | O_TRUNC` target is
missing, the open saves the pathname and starting directory. Creation and
descriptor publication wait for admission. Parked calls stay outside the
ownership queue and exec skips them on every retry. The quiescer reopens
admission on drain completion or cancellation.

When a provider arms a wait before moving any bytes, the request releases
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
stored with the TCB field under the task lock and loaded without it only by
stealing. A write without the task lock counts `queue_asserts`.

A process stores only its lifecycle (created, live, zombie, exited);
`state()` is `derived_state()`: running, runnable or blocked as its live
threads are. No thread transition rewrites a process state. Both derived
state and the live thread count use the process slot's `task` lock,
including singleton checks at syscall entry, continuation dispatch and
credential changes. Teardown uses that group's thread placements to vacate
its CPU slots. Other CPUs can change their caller records while the kernel
lock is held.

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

- `pick(cpu)` takes the next entry from the CPU's own queue (bounded by the
  count it found plus one), then steals the oldest entry another online queue
  holds for this CPU, try-locking victims in order of length; the steal
  predicate loads only the slot mirrors. Each entry is validated under its
  task lock against the queue it came from: a stale entry (slot reused) or a
  superseded one (the thread names another queue) is dropped and leaves the
  field alone; one the affinity no longer admits is queued again where it may
  run. A runnable thread becomes running; a probed one stays blocked until its
  resume completes the wait (`resume_current`). Pick fills the `CpuSlot` and
  takes the slot pin of spec 3.2 (b).
- `put_prev(cpu)` (and `vacate_cpu_slot`, which `activate(0)`, exit and exec
  use) turns a running thread back to runnable, queues it if
  it may run, drops the CPU-slot pin and releases `on_cpu` last.
- `enter_idle(cpu)` is the idle side of the handshake: it publishes the CPU
  idle, fences and loads the queue counts. `halt` when every queue is empty;
  `own_work` (the flag is cleared) when its own queue holds entries;
  `steal_hint` when only other queues do, so the caller may try one more steal
  and then halts with the flag published. A push to its own queue after the
  fence sees the flag and wakes it.
- `set_online_cpus`, `configure_cpus`, `offline_cpu(cpu)` and `online_cpu(cpu)`
  keep each queue's closed flag equal to "the CPU is offline". A CPU that
  leaves the online set has its queue closed and popped, and every live entry
  placed again on an online queue (stale entries are dropped), so no thread is
  lost or queued twice. `online_cpu` reopens the queue.
- Placement (`select_cpu`/`select_from`) prefers the last CPU while it is
  online and allowed, then the allowed online CPU with the shortest queue
  (lowest id on a tie), and otherwise CPU 0, never an offline CPU. CPU 0 runs
  such an entry only when the affinity names no configured CPU. A push a
  closed queue refuses tries the next allowed CPU.
- `audit_queues()`, run by CPU 0 every 256th step in debug and release
  kernels (spec 4.10), visits every live user process under `task_table` and
  then its `task` lock. A thread that may run but is neither on a CPU nor
  queued (orphan_runnable), or is blocked without a pending wait
  (stuck_completed), is made runnable and queued; each repair counts
  `audit_repairs` (OK_SMP_AUDIT), which the gates require to stay 0.
- The poll audit (spec 4.10): every fourth queue audit, `probe_poll_waiters()`
  probes and queues every parked poll. At its pick, `audit_probed_poll`
  (src/user/runtime/wait.cpp) first resolves the owner's poll object, then
  checks its exact ticket, reason and key together under the task lock.
  Sleep and relative-lock admission use the same task-locked snapshot
  through classification. A completed channel can identify a continuation
  but cannot authorize another park. Probes, channel links, deadline arms
  and futex moves require a live process and thread with the exact pending
  ticket under the task lock. When a poll is ready while its ticket is still
  pending, the audit distinguishes these cases.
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
- Completed waits are counted per CPU and per source (`wakes()` sums them).
- The explicit `enqueue_thread`, `dequeue_thread`, `mark_on_cpu` and
  `clear_on_cpu` remain for the hosted models; they take the same task
  locks.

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
to kick; the group's next picked thread exits it. Fork publishes its child
with `publish_fork`, which refuses a parent with a pending exit under the
task table, and no thread joins a group with a pending exit or a
transition. A syscall a frozen thread trapped stays pending with
`syscall_deferred` (and its MIPS delay-slot exclusion in
`syscall_delay_slot`), and its dispatch after a thaw is that trap's. `stopped_processes()` scans the slots' stop flags.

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
| A process's dynamic state and its eight TCBs: run state, `on_cpu`, `queued_cpu`, probe, frozen, pending exit, affinity | that slot's `task` (52) |
| One CPU's run queue | its `run_queue` (56) |
| Wait channels | `wait_hash` (50), 64 buckets |
| Deadlines | `deadline` (54) |
| The broken-affinity ring | `affinity_report` (86) |
| The online mask | an atomic word with one writer, CPU 0 |
| Descriptions, pipes, terminals | `ofd_table` (32), `pipe` (34), `tty` (36) |

`pick`, `put_prev`, `complete_wait`, the probe and stop/continue take no
kernel lock. These entry points still require it (`check_bkl`), which is why
fork, clone, exec, exit and wait still dispatch under the lock:

- `create_process`, `create_user_process`, `create_thread` and the other
  creators;
- `fork_process`, `replace_image`, `finish_process` and `exit_thread`;
- `reap_process`.

Their lineage writes also hold the task table, so the free readers
(getppid, getpgid, getsid, kill's lookups) see a consistent tree.


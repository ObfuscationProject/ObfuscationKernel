# Read-copy-update

Kernel code and native modules share one domain. Only
`src/core/module_tasks.cpp` in the kernel library defines the production
platform, records, coordinator and task service. It selects CPU identity,
capacity, pass operations and lock type together. The boot image, SDK glue
and native modules may lack `OK_ARCH_SMP_START`. They call out-of-line
hooks, including for guard checks, checkpoints and the boot idle path.
Only standalone models and isolated execution probes can omit the service.

RCU protects the lifetime of objects reached through replaceable pointers.
[Retained RAM directory lookup](filesystem.md#retained-ram-lookup) uses
this domain when immutable indexes are enabled. A hosted model can give
`BasicRcu` its own platform and `RcuState`.

On SMP, the [archive page cache](../../src/user/runtime/image_cache.hpp)
publishes immutable keys and
weak frame handles. The reader copies the entry, leaves RCU and asks the
page pool to retain the exact live generation. A local copy can outlive a
publication because the archive is permanent and the handle alone never
permits a page access. A writer reserves a snapshot before taking the
cache lock and queues retirement after dropping it. The pool has 512 slots plus 64 spare
records with a 64 KiB charge limit. If full, the writer skips shared
publication. A miss, including a transient empty slot during replacement,
can always use the original page reservation.

## Readers

Use a short `smp::RcuReadGuard` in non-preemptible kernel code with interrupts
masked. Guards may nest. Leave on the same CPU. For example, given an
atomic pointer to an immutable index, copy the answer before leaving.

```cpp
smp::RcuReadGuard guard;
const auto* index = guard.load(published_index);
return index ? index->count : 0;
```

The acquire load sees initialized data. Access immutable data or fields
synchronized separately, such as atomic words. Checking a generation after
racing an ordinary C++ write cannot repair the race. Take an independent,
validated reference before carrying an object out of the section. A
non-waiting try operation may fail and fall back after the guard ends.

- Do not sleep, yield, park, switch tasks, migrate, enter user mode or idle.
- Do not wait for a device, another CPU, a grace period or a callback.
  Avoid serving gates, the BKL, position locks, user access and fault handling.
- Do not call arbitrary module, filesystem or driver code or pass a borrow
  into a continuation. Interrupt handlers and timer and RCU callbacks must
  stay outside readers.

A failed guard entry or void module read lock traps, including on depth
exhaustion. Returning would leave the caller without a matching hold.
Only the owning CPU changes its depth. Entry and exit use local loads and
stores with compiler fences. They take no lock and perform no shared atomic
read-modify-write. A quiescent report inside any reader does nothing.

## Publication, retirement and waiting

Serialize writers and prepare the replacement and its retirement storage
before committing. Save the old pointer under the writer lock. Publish the
fully initialized replacement with `smp::rcu_publish(root, replacement)`
(release), or publish a null pointer to remove it. Unlink the old object
from **every** lookup path. Retain its storage and all objects it exposes
until a full grace period and any independent references have ended.

Choose one retirement path after dropping locks that conflict with it.

- For deferred disposal, embed a zero-initialized `smp::RcuHead` and call
  `smp::call_rcu(old->head, dispose)`. Do not reuse a queued head. CPU 0
  invokes `dispose(head)` in atomic context with the coordinator lock
  released. It may free its containing object or queue the head again.
  Hand blocking cleanup to a kernel task. The submitting owner supplies
  storage and must bound its backlog.
- For synchronous disposal, check the status of `smp::synchronize_rcu()`.
  Success covers a full period after the request. Callbacks can still be
  ready or running. Keep the object on failure.
- Before tearing down callback code, stop submissions, including requeues,
  then check `smp::rcu_barrier()`. It waits for the FIFO prefix captured on
  entry, including a callback executing on CPU 0. A later enqueue may still
  be pending. The module loader counts the executing owner through return.
  Failed init or successful exit closes the same generation for timers,
  delayed work, tasks and RCU. A producer admitted before closure counts
  through enqueue. These producers and pending, ready or executing callbacks
  prevent the first destructor from running. Generation exhaustion refuses
  new loads and device publications, so stale contexts cannot match again.

Both waits check admission before requesting a period or capturing a prefix.
Readers, atomic callbacks and secondary CPUs holding the BKL are refused.
Lock-debug builds also refuse a class A holder. CPU 0 can drive callbacks
itself. A secondary holding the BKL could keep CPU 0 from its next dispatch.
Retry outside the locked operation after releasing locks needed by other
participants or callbacks. The task service supplies cooperative waits and
wakeups. Native modules use the existing
[context-checked exports](module-services.md#rcu) and the same head layout.

### Bounded kernel storage

`src/smp/rcu_pool.hpp` reserves a fixed slot with an intrusive head and
charges its full size, including padding, before publication. An abandoned
reservation rolls back. A published object keeps the charge through removal
and callback execution until the callback returns its slot. This conservative
limit covers live and deferred objects together. The pool must outlive its
callbacks. The writer clears the old root before enqueue and can leave it
empty on refusal, using the locked lookup. No wait or further reservation
is needed to discard a cache. Module-owned heads use their existing path.

At 75% of the usable slot capacity (bounded by both slot count and byte
limit), optional reservations decline without taking the pool lock.
Builders recheck the charge under the lock. Reclamation and abandoned
reservations reopen admission below the threshold. This is local pressure
control. Accelerated grace periods and additional CPU kicks are deferred.

## How a period ends

The rank-49 `module_rcu` lock serializes period targets, participant changes
and the global pending and ready FIFOs. A request during a period targets
the following full period. The 64-bit period and FIFO counts stay under the
lock. Exhaustion stops the kernel before a stale target can become valid.
There is no 64-bit atomic requirement.

### Ordering on aarch64 and rv64

The argument uses C++ atomic ordering on both profiles. It assumes a
non-preemptible owner with interrupts masked, kernel CPU identity on every
hook, a single serialized writer for each replacement, and no borrow
surviving a reader. The owner alone changes its depth, counter and mode.
The coordinator may set the sample bit on any participating CPU.

1. **Removal precedes the covering sample.** `rcu_publish` stores the new
   pointer with `memory_order_release`. Removing all paths to the old
   object is sequenced before `request_period` or `call_rcu`. Under
   `rcu_lock_`, `request_locked` chooses `rcu_completed_ + 1` when idle
   and `+ 2` during a period. An existing snapshot cannot cover a later
   removal. The ranked lock uses `locked_.clear(release)` and successful
   `locked_.test_and_set(acquire)`. Handoffs carry removal to the covering
   `start_period_locked`, even on another CPU.
2. **The sample publishes and observes.** For each participant the
   coordinator executes `passes.fetch_or(RcuCpu::sampled, seq_cst)` and
   saves the returned value ORed with bit 2. Bits 0 and 1 encode mode.
   `RcuState::pass` calculates the next upper 29 bits from
   `passes.load(relaxed)` and executes `passes.exchange(next, seq_cst)`
   with the new mode and bit 2 clear. Both RMWs acquire the immediately
   preceding modification and release to the next one in that word's
   modification order. A sample between the preliminary load and exchange
   still precedes the exchange. Repeated samples, including ones that leave
   the same bits set, carry the ordering forward.
3. **An active sample needs a later pass.** Reader entry and exit use
   relaxed `nesting` loads and stores and `atomic_signal_fence(seq_cst)`
   just after increment and just before decrement. These are compiler
   boundaries. The guard loads the pointer with `memory_order_acquire`.
   A checkpoint's relaxed sample-bit test can miss a request and delay
   progress. Neither that test nor the relaxed mode test grants credit.
   `report` checks zero depth and kernel mode before the owner's exchange.
   A reader spanning the sample therefore finishes its accesses before
   any qualifying release. In `period_passed_locked` the coordinator uses
   `passes.load(acquire)` and requires inequality with the saved word.
   Coherence excludes a value older than its own sample. Every later
   owner exchange clears bit 2, even at counter wrap, and no other period
   can resample while this obligation remains. Acquiring the changed word
   orders reader accesses preceding that pass before reclamation.
4. **A new reader after credit cannot see the removed pointer.** The
   exchange after the sample acquires the removal through that sample.
   The replacement store happens before later pointer loads, so atomic
   coherence excludes the old publication. An exchange ordered before an
   active sample cannot supply its later pass.
5. **User and idle credit is two-sided.** Entry checks zero depth and
   exchanges to user or idle. If it follows an active sample it supplies
   the required pass. If the sample sees that extended mode, it acquires
   the entry and can credit the CPU immediately. The next resume exchanges
   to kernel mode and acquires the sample before a protected lookup. If
   resume came first, the sample sees kernel mode and needs a later pass,
   unless a further extended entry already ended that interval.
6. **Completion and membership use the same lock.** After all obligations
   clear, the coordinator increments `rcu_completed_` and moves eligible
   heads to the ready FIFO. Lock handoff orders those observations before
   a successful waiter or dispatcher. The dispatcher increments
   `rcu_callbacks_run_` under the lock only after invocation returns.
   A join acquires prior publications under this lock. Departure checks
   zero depth, exchanges a final pass and removes the participant and
   its outstanding bit under the lock. An online-mask change alone grants
   no credit.

### Entry and membership

The [idle wait](interrupts.md) reports idle around each halt attempt.
An idle CPU can therefore cover a grace period without a periodic tick.
CPU 0 checks pending work again inside the idle window. A remote callback
that needs service cancels the window and kicks CPU 0.

On aarch64 the EL0 vectors read the kernel-only `TPIDR_EL1`. On rv64 the
native vector checks MPP before using the saved kernel stack and restores
kernel `tp` before reinstalling `mtvec` or enabling interrupts. Both resume
before IRQ dispatch, including masked idle wake. On x86_64 user entries
swap GS before per-CPU access. Only maskable kernel IRQs resume RCU.
NMI and machine check use fatal IST stubs at both privilege levels.
They bypass thread capture and use raw diagnostics without consulting GS,
including in either GS transition. On x86_64, aarch64 and rv64 the native
trap path resumes RCU before IRQ dispatch. On these SMP backends the
common wrapper resumes only on a refused entry after a successful RCU
transition. On the UP backends and in hosted models it closes each user
window. Translation windows, TLB invalidations and page pins retain
their own rules.

CPU 0 participates permanently. A secondary waits for explicit admission,
then claims `joining`, validates identity and joins before acknowledging
startup. A cancelled join must retire locally if it succeeded. A failed
departure traps with the record halted. Scheduler removal and stop timeouts
cannot retire another CPU. Restart preserves period and FIFO history.

The seven UP profiles select one record, an UP lock and relaxed local
pass loads and stores. Callbacks still require a safe boundary and a later
dispatch. No compare-exchange is needed on i386.

Loop and cooperative task boundaries report passes. Each user entry on
CPU 0 still crosses a quiescent state when it keeps the slot across
syscalls. A new grace-period request posts to CPU 0 and outstanding work
prevents a repeat at admission. Callbacks run in the task loop. Long kernel loops
call `smp::rcu_checkpoint()` between independent batches, including mapping,
filesystem, network, device and hotplug work. A checkpoint checks the
sample bit and depth without allocating, taking a lock or invoking callbacks.
It is safe above rank 49. An IPI alone gives no credit. Progress assumes
each active reader eventually leaves, each CPU reaches a boundary and CPU 0
returns to the task loop.

## Diagnostics and models

Lock-debug builds report block, switch, depth, context, retire, hotplug and
barrier assertions on `OK_SMP_KERNEL_CHECKS`. `OK_SMP_RCU_SITE` names the
CPU, first offending operation and outer reader when present. Exported
hooks replace sites outside the kernel image with permanent hook names
before recording a reader, violation or checkpoint. This also keeps stall
snapshots valid after unload. The module fixture verifies its intentional
violations separately. A debug poll after 100 ms and again after one second
can emit `OK_RCU_STALL` with the period, elapsed time, CPU, depth, reader
and last checkpoint. Timeouts never grant permission to reclaim.

`scripts/test_rcu.py` and `scripts/test_kernel_tasks.py` exercise hosted
models with simulated CPUs, including real ranked locks in the concurrent
builds. The RCU runner also inspects freestanding object imports, links
separate boot, SDK and module callers against the hosted kernel service,
checks x86 reset and assembly ordering and exercises the x86 classifier
and fatal stubs with synthetic frames. Actual trap entry, idle wake, CPU
parking and restart, the module fixture and the SMP grace period require
guest qualification.

The debug SMP test point uses a 64-object pool. Every CPU checks the
published sequence inside a reader. CPU 0 replaces it, checks FIFO callback order,
poisons each retired sequence with zero and checks a timed barrier before
reuse. The single-CPU loop runs for 1.6 seconds. On a multi-CPU boot one
secondary parks and rejoins with work outstanding after 800 ms.
A fresh 800 ms publication window starts on
restart, even if hotplug ran past the original 1.6 seconds. All CPUs
must observe replacements before and after the cycle. The final barrier
covers removal of the last pointer. `OK_SMP_RCU_STRESS` reports periods,
callbacks and the maximum time from sampling to completion in microseconds
(rounded up), including the hotplug interval. Normal barriers remain untimed.

## What can keep its current ownership

An independent atomic word, a retryable seqcount over atomic words, a
fixed slot with validated identity and a pin, or data already covered by
a suitable lock needs no RCU grace period. Keep descriptor references,
process and thread pins, device and DMA ownership, mapping lifetimes and
translation windows. RCU cannot serialize mutation or provide a reference
that survives a wait.

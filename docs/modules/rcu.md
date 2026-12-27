# Read-copy-update

Kernel code and native modules share one domain, `ok::smp::rcu` in
`ok/smp/rcu.hpp`. It protects the lifetime of objects reached through
replaceable pointers. No kernel lookup table has been converted. A hosted
model can give `BasicRcu` its own platform and `RcuState`.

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
  `smp::rcu.call_rcu(old->head, dispose)`. Do not reuse a queued head. CPU 0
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

Both waits require a context that may block or drive kernel tasks. Release
locks needed by other participants or callbacks first. The task service
supplies cooperative waits and wakeups. Native modules use the existing
[context-checked exports](module-services.md#rcu) and the same head layout.

## How a period ends

The rank-49 `module_rcu` lock serializes period targets, participant changes
and the global pending and ready FIFOs. A request during a period targets
the following full period. The 64-bit period and FIFO counts stay under the
lock. Exhaustion stops the kernel before a stale target can become valid.
There is no 64-bit atomic requirement.

On SMP a CPU publishes its pass counter and kernel, user or idle mode in
one 32-bit word. The coordinator samples each participant by setting a bit
with a sequentially consistent read-modify-write. Each local pass advances
the counter and clears the sample bit with a sequentially consistent
exchange. This makes a post-sample pass distinguishable even at counter
wrap. The coordinator acquires the changed word before giving credit.

- A sampled user or idle CPU can stay out for many periods. Its return
  exchange acquires publication through the sample before new reads. If it
  returned first, the sample sees the CPU active and requires another pass.
- Entry after a sample is itself a pass. Trap and wake paths on the SMP
  profiles resume before serving interrupts. The common wrapper also
  closes failed user entries. Translation windows, TLB invalidation and
  page pins keep their independent rules.
- CPU 0 participates permanently. A secondary joins under the coordinator
  lock after identity validation, before serving work. Its new incarnation
  sees previous publications and owes no pass for an older snapshot.
  Scheduler removal and stop timeouts leave the obligation intact. Only
  the departing CPU, outside readers and after its final interrupt service,
  can discharge it and leave. Restart preserves FIFO and barrier history.
- The seven UP profiles select one record, an UP lock and ordinary local
  pass loads and stores at compile time. Callbacks still wait for a safe
  boundary and a later dispatch. No compare-exchange is needed on i386.

Loop and cooperative task boundaries report passes. Long kernel loops
call `smp::rcu_checkpoint()` between independent batches, including mapping,
filesystem, network, device and hotplug work. A checkpoint checks the
sample bit and depth without allocating, taking a lock or invoking callbacks.
It is safe above rank 49. An IPI alone gives no credit. Progress assumes
each active reader eventually leaves, each CPU reaches a boundary and CPU 0
returns to the task loop.

## Diagnostics and models

Lock-debug builds report block, switch, depth, context, retire, hotplug and
barrier assertions on `OK_SMP_KERNEL_CHECKS`. `OK_SMP_RCU_SITE` names the
CPU, first offending operation and outer reader when present. The module
fixture verifies its intentional violations separately. A debug poll after
100 ms and again after one second can emit `OK_RCU_STALL` with the period,
elapsed time, CPU, depth, reader and last checkpoint. Timeouts never grant
permission to reclaim.

`scripts/test_rcu.py` and `scripts/test_kernel_tasks.py` exercise hosted
models with simulated CPUs, including real ranked locks in the concurrent
builds. Guest qualification covers trap entry, idle wake, CPU parking and
restart, the module fixture and the SMP grace period.

## What can keep its current ownership

An independent atomic word, a retryable seqcount over atomic words, a
fixed slot with validated identity and a pin, or data already covered by
a suitable lock needs no RCU grace period. Keep descriptor references,
process and thread pins, device and DMA ownership, mapping lifetimes and
translation windows. RCU cannot serialize mutation or provide a reference
that survives a wait.

# IRQ admission and idle qualification

The [driver contract](../modules/modules.md#device-completion-and-irq-polling)
describes the pending SDK changes. See [interrupts](../modules/interrupts.md)
for the admission ordering and timer limits.

## Wait sites examined

| Path | Admission or reason no halt occurs |
| --- | --- |
| `include/ok/interrupt/platform.hpp`, `src/interrupt/platform_irq.cpp` | `DeviceCompletion` takes a line sample before a driver probes readiness. Explicit queue events allow a finer predicate. |
| `src/fs/ext4_journal.cpp`, `src/fs/page_cache.cpp`, `src/user/runtime/file_io.hpp` | Checkpoint submissions enter the provider poll, register exact tickets and recheck. CPU 0 carries a sample from before polling into idle. Retain the 1 ms fallback. The blocking queue implementation belongs to the OS driver. |
| `src/interrupt/console_ring.hpp`, `src/core/kernel_main.cpp`, `src/core/kernel.cpp`, `include/ok/net/service_gate.hpp` | The same sample covers the console and link passes. Pending posts, reposts and an earlier network deadline independently cancel idle. |
| `include/ok/sched/kernel_tasks.hpp`, `src/core/module_tasks.cpp`, `src/user/runtime/deadline_service.hpp` | Non-task callers wait on a sequence. CPU 0 keeps the scheduler deadline while driving this wait. A kernel task already enqueues before checking and retains a pending wake through switching. |
| `src/user/runtime.cpp`, `src/user/runtime/entry.cpp`, `src/user/runtime/smp.cpp` | Shutdown closes step admission, drops the kernel lock and waits on step exit up to its original deadline. |
| `src/core/native_shutdown.cpp`, `src/core/shutdown_commit.hpp`, `src/smp/bringup.cpp` | TX drain, final storage polling and park acknowledgement use bounded service or polling. IRQ retirement forces device polling for the final flush. |
| `src/interrupt/idle_deadline.hpp`, `src/arch/x86_common/timer.hpp`, `src/arch/{aarch64,rv64,x86_64}/smp.cpp` | One-shot deadline service on CPU 0, remote kicks and routed IRQs on idle secondaries. |

## Review regressions

CPU 0 owns the next scheduler deadline both in normal idle and while
driving a module wait outside a task in the active native runtime. It
publishes the idle window before reading the scheduler head. An earlier
remote arm cancels the window and sends a kick. The final masked check
sees cancellation even if the kick was already taken. A module sleep ends
at the earlier of the scheduler head and the module's limit. A due head
requires expiry service or a retry before another sleep. The head includes
the wait queue and all process timer queues. A module wait checks reviews
posted to CPU 0. A selected thread's CPU timer limits its next user entry
without forcing the sleeping module to poll.

The IRQ router publishes every retry before scanning subscribers. CPU 0
gets a return-work post. Remote line and any-line waiters get a device
IPI even when the preceding completion signal came before registration.
Retries leave affinity alone. A pending batch starts with bounded local
controller service, including when the caller is a device waiter.

| Finding | Hosted regression and required observation |
| --- | --- |
| P1 Remote deferred completion | `check_irq_poll` suspends a remote drain between completion and republication. Both specific and any-line subscribers receive an IPI without a tick or a routing change. |
| P1 Fresh interrupt starvation | `check_irq_poll` holds a sharer and an unrelated line at the model controller during a backlog. Both reach handlers before the busy queue empties, including through `DeviceCompletion::wait`. |
| P1 8259 secondary wait | `check_event_wait` and `check_final_flush` require polling on a secondary for finite and unlimited device waits. A `software_event` wait can still take a remote signal. |
| P1 Scheduler ownership | `module_wait_deadline` arms and shortens a parked thread's ticket during an unlimited module wait, checks an earlier caller limit, runnable timeout and process deadlines. `check_event_wait` cancels after timer programming without a pending kick. |
| P2 Consumed park kick | `consumed_park_kick` checks that stopping and the return-work post precede IPI delivery. It consumes the kick on both sides of idle admission and requires another pass through the stopping check. |
| P2 Slow notification suppression | `check_irq_poll` charges suppression more than the time budget on every pass. Each batch consumes one record until the queue rearms. |

## Profile coverage by inspection

| Profiles | Controller service between batches |
| --- | --- |
| i386, x86_64 | Short interrupt window on CPU 0 for the 8259. The x86_64 I/O APIC route also serves local interrupts on secondaries. |
| arm32, aarch64 | GIC claim and completion, with a bounded claim loop on aarch64. |
| rv32, rv64 | PLIC claim. RV64 also checks pending software interrupts. |
| loongarch64 | EIOINTC claim. |
| mips, mips64 | CP0 pending check before the Malta 8259 poll. |
| ppc | MPIC claim. |

All ten share the router, poll budget and module wait code. Remote
republication, secondary idle and CPU park apply to x86_64, aarch64 and
rv64. Only x86_64 has the SMP 8259 fallback.

## Checks

- The hosted IRQ model merges publication, final check, halt and producer
  steps under sequential consistency. It assumes pending controller delivery
  and no sequence wrap. It also injects signals at the actual C++ admission
  boundary and covers shared-line moderation, rearm, deadlines and wrap.
- The kernel task model exercises a wake during a false predicate and a
  remote grace period completed without an interrupt. The
  desktop loop fixture checks sampling order and shutdown boundaries.
- In guests, check all ten timer and controller paths with no deadline,
  an earlier inserted deadline and a sustained device load. Include Malta
  across several Count wraps, quiet secondary CPUs, remote IRQ drains,
  RCU callbacks, CPU park and shutdown under I/O. Exercise both PC routes.
- On SMP, keep CPU 0 in an unlimited module wait while a secondary arms
  a shorter sleep, then goes idle. Have the woken thread complete the
  module request. With `smp_unlocked=n`, race park against a secondary
  acquiring the kernel lock. Check shutdown and offline acknowledgement.
- Build the paired OS against the matching SDK. Exercise a real driver
  signalling during sleep admission and enqueuing during rearm, including
  shared lines and teardown. Hosted tests cannot verify hardware ordering,
  IPI delivery, timer latency or module integration.

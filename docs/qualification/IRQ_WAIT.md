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
| `include/ok/sched/kernel_tasks.hpp`, `src/core/module_tasks.cpp` | Non-task callers wait on a sequence. A kernel task already enqueues before checking and retains a pending wake through switching. |
| `src/user/runtime.cpp`, `src/user/runtime/entry.cpp`, `src/user/runtime/smp.cpp` | Shutdown closes step admission, drops the kernel lock and waits on step exit up to its original deadline. |
| `src/core/native_shutdown.cpp`, `src/core/shutdown_commit.hpp`, `src/smp/bringup.cpp` | TX drain, final storage polling and park acknowledgement use bounded service or polling. IRQ retirement forces device polling for the final flush. |
| `src/interrupt/idle_deadline.hpp`, `src/arch/x86_common/timer.hpp`, `src/arch/{aarch64,rv64,x86_64}/smp.cpp` | One-shot deadline service on CPU 0, remote kicks and routed IRQs on idle secondaries. |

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
- Build the paired OS against the matching SDK. Exercise a real driver
  signalling during sleep admission and enqueuing during rearm, including
  shared lines and teardown. Hosted tests cannot verify hardware ordering,
  IPI delivery, timer latency or module integration.

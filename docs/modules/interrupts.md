# Interrupts

`ok::interrupt::InterruptDispatcher` owns 256 vectors and dispatches
`ok::arch::TrapFrame` instances to registered handlers.

Handlers can be classes derived from `InterruptHandler` or function objects that
satisfy `InterruptCallable`.

`DispatchMode` records the interrupt path selected by `KernelConfig`:

- `direct`: invoke the registered vector handler immediately.
- `priority_masked`: reserved mode for controller-level priority masking.
- `deferred`: reserved mode for bottom halves or deferred procedure calls.

The baseline registers vector `32` as the timer interrupt and increments the
built-in timer driver.

Each CPU counts successful dispatches in its own vector table.
`handled_count` sums the CPU rows. [Procfs](procfs.md) shows the online
CPU columns for named handlers and includes offline CPU history in the
aggregate interrupt count. This measures calls through the dispatcher.
It cannot establish that a hardware line fired.

## Platform interrupt lines

The optional x86_64 [liblinux boot worker](liblinux.md) temporarily borrows
the PIC and PIT before this service starts. Its dedicated INTx line stays
masked until the worker acknowledges the matching event. The supervisor
resets the device and restores the controller before native handoff.

The persistent network worker uses this service on x86_64 and aarch64.
A transmit binding under the network gate reads the PCI ISR or acknowledges
the MMIO interrupt, records the generation and wakes the CPU 0 task. The
task coalesces notifications and validates the event sequence on ACK.
Unbind joins the last handler before reset and memory retirement.

`ok/interrupt/platform.hpp` is the platform interrupt service over the
profile's `PlatformIrqChip`, selected at compile time: the 8259A pair (i386),
the I/O APIC with the 8259A pair as fallback (x86_64), GICv2 (arm32, aarch64), the PLIC (rv64, rv32), EIOINTC with PCH-PIC
(loongarch64), Malta's 8259 pair behind the GT-64120 (mips, mips64) and the
MPIC (ppc). Trap paths run a bounded top half per line: acknowledge, mask,
mark pending, end of interrupt. The router has 256 line slots. Bottom halves run the bound handlers (up to
four per line) and unmask the line; the kernel loop drains them and waits for
an interrupt when no thread is runnable and no device event is left to serve.
`TrapKind::interrupt` reports a device line that preempted user code.
`virtio_mmio_line()` and `pci_intx_line()` give drivers their board's line.
For a claimed PCI function use [the native PCI calls](drivers.md#native-pci-attachment).
They swizzle INTx through bridges and resolve FDT interrupt maps on virt.
MSI and MSI-X use exclusive edge lines on the same router. x86 reserves
vectors 64 through 95 for local APIC messages, GICv2m supplies SPIs and
LoongArch uses EIOINTC vectors 64 through 255 for PCH-MSI. The PLIC,
Malta PIC and e500 MPIC paths support INTx. A shared INTx source is
masked at its function so its peers can keep receiving interrupts.

Bus-zero drivers read the pin and line registers through `ok/arch/pci_config.hpp`.
This includes the LoongArch rescue input devices. Their bottom halves
acknowledge INTx by reading the Virtio ISR in device MMIO.
The native runtime calls `hw::initialize` and `interrupt::start_platform_irqs`
before mounting the archive and selecting the root. Failure to start the
controller emits `OK_IRQ_FAIL`. Boot continues with device polling.
See `src/user/runtime/entry.cpp`.

At an elapsed [file slice](scheduler.md#file-syscall-continuations) the
runtime returns through the step guards even if the router has no pending
line. With the controller started, `service_slice_interrupts()` gives
the CPU a bounded interrupt window on x86 or polls its controller on the
other profiles, then drains pending bottom halves. This also covers
lines still masked at the CPU. Before scheduling, the native step polls
pending ext4 submissions outside interrupt context and wakes their exact
wait tickets. The retry deadline covers missed interrupts.

### Several CPUs

`IrqRouter` (`ok/interrupt/irq_chip.hpp`) keeps its line records, handler
lists, statistics and every controller read-modify-write sequence (GICD_ICFGR,
the PLIC enable words and thresholds, the 8259 mask shadow, the I/O APIC's
index/data register pair) under one
`irq_router` lock, taken with interrupts masked and released before a
handler runs. Live bound-line and handler-range reports take the same
lock as binding and removal. Under one hold a drain claims the pending line and copies
its handlers. Only one CPU runs them at a time. The line stays masked
from its top half until the handlers return, except for edge-triggered
lines on chips that lose masked edges.
`pending_count` covers the handlers bound when the event arrived. Removing
one lowers it. A sharer joining later waits for the next interrupt.
The last unbind drops the pending event and marks the line `retired`,
so a drain still running the old handlers cannot unmask a new binding.
The driver still quiesces its device before it unbinds. Even raw removal
returns busy inside a local snapshot of the line. Defer removal of self
or peer until the snapshot finishes. A failed final mask leaves the
handler registered for retry.

If the line is already running, a drain leaves it pending. Every retry
(running line, two-pass limit or deferred handler) republishes the summary,
posts CPU 0 and scans line and any-line waiters outside the router lock.
A waiter can have sampled the completed batch before this publication.
Only hardware arrivals can move affinity to a sole waiter.
A handler can use [bounded polling](modules.md#device-completion-and-irq-polling).
The router combines deferred sharers with the hardware snapshot, drops
removed sharers and yields the line after a deferred pass. The device
suppresses its own notifications. The controller reopens the shared line
unless another hardware interrupt is pending. Before draining a pending
batch the CPU serves its local controller once, as for a file slice.
This bounded service runs without halting or recursively draining, even
when a busy queue prevents both idle and user entry.

Any CPU can drain pending lines. CPU 0's loop keeps the big kernel lock
(BKL) during boot and forced dispatch (`smp_unlocked=n`). In the normal
native runtime it drops the BKL before draining. Secondary CPUs and drivers
waiting inside syscalls can also drain. Handlers inherit the caller's lock
state. A driver must synchronize ring access across submission, completion,
reset and handlers of other lines, even if its caller holds the BKL.
Bottom halves take locks ranked `device` or higher and cannot sleep.

Only the boot CPU consumes event sources. A remote post that finds a
source idle sends CPU 0 an IPI (`ipi_device`). A remote bottom half that
needs another pass also wakes CPU 0 if it already committed to sleep.

Built-in platform attachment holds the kernel lock and uses
`bind_platform_irq`. Native modules cannot use raw binding or removal.
Once checks are armed a missing lock returns denied before touching the
router. For delayed attachment embed
`DeviceIrq<Kind>` with the owner and handler. Call `bind_device_irq` and
`unbind_device_irq` under the network service gate for transmit and under
the handle's own `request_gate()` for block and entropy. Only these two
bindings store a request gate. Use that same gate for requests. Leave attachment retryable after a gate refusal.
The router matches the binding identity as well as handler and device.
Removal refuses local snapshots and waits for remote ones. Keep the device
and binding alive through removal.
A nested entropy call gets the same checks as a direct one.

On controllers that can target CPUs (`RoutableIrqChip`: GICv2 through
GICD_ITARGETSR, one target per line; the PLIC through hart h's M-mode context
2h; the I/O APIC through each redirection entry's physical destination) a
line bound while N CPUs are online goes to the (line mod N)-th online CPU in
logical order. aarch64, rv64 and x86_64 route this way; arm32 and rv32 run
one CPU, and i386 keeps the 8259 on CPU 0. A line follows its device waiter:
when a top half wakes exactly one remote device waiter with an IPI,
it also moves its line there (`IrqRouter::follow()`), so the next completions
of a driver that keeps waiting on that CPU end its halt directly; otherwise
every remote completion costs an IPI. `retarget_platform_irq()` moves one
bound line and pins it, and follow() leaves pinned lines alone. `retarget_platform_irqs_away(cpu)` prepares CPU hotplug: it
decides and moves every line delivered to `cpu` under the router lock
(`IrqRouter::retarget_away()`), spreading them over the other online CPUs.
Called on `cpu` itself with interrupts masked, it then serves what that CPU's
controller interface already accepted (a vector in the local APIC's IRR,
ISR_EL1.I, mip.MEIP) so its top half runs and completes there; an x86 level
line would otherwise stay blocked behind its Remote IRR. A pending,
unclaimed GIC or PLIC interrupt instead follows its new target. CPU hotplug
(`smp::stop_secondary_cpu()`) calls it on the leaving CPU after that CPU
cleared its online bit: every routable chip (GICv2, PLIC, I/O APIC) refuses a
CPU outside the online mask, and the router asks it under its lock, so a
follow() that moved a line there earlier is undone by the move and a later
one is refused. The native probes exercise it as well.
Secondary CPUs run top halves from their user trap path, their idle wait and
while they spin for the kernel lock (`lock_kernel_serving_interrupts()`,
`serve_local_interrupts()`): a lock holder may be waiting for a line routed to
the spinning CPU. A free syscall (mode `KERNEL_FREE`) waits for its device
like a lock holder and drains its own bottom halves; a driver that polls with
interrupts masked calls `smp::serve_while_polling()` on every pass, which in
that mode serves the CPU's pending top halves and IPIs. A lock holder waiting
for a line routed to a CPU whose free syscall polls a device is therefore not
stalled until the poll ends; the native probes check this on aarch64, rv64
and x86_64.

`wait_for_interrupt()` halts the calling CPU with interrupts masked until it
takes a device line, a tick (a secondary CPU's local timer) or an IPI. Each
CPU has its own wake flag. A device waiter publishes that it waits before it
checks for pending lines; a top half on another CPU marks its line pending
before it reads who waits and sends each waiter an IPI, which stays pending at
the waiter's controller until its halt claims it, so no wake is lost. On
aarch64, rv64 and x86_64 (on the I/O APIC) a driver waiting inside a
syscall on a secondary CPU can halt there. A caller that already holds the
kernel lock retains it across the wait. An x86_64 boot left on the 8259
fallback polls there. This includes finite and unlimited event waits on
specific lines and on any line. The `software_event` selector omits the
line subscription for a condition independent of device service.

A line wait alone cannot detect a remote completion that already drained
the line. For a predicate use `wait_for_event`. Sample before the predicate.
The waiter publishes its CPU bit and tests the expected sequence after
programming the timer, with local interrupts masked on every profile.
The producer publishes the condition, increments the sequence and reads
the waiter mask. These four operations on the event are sequentially
consistent on SMP. If the last check sees the old sequence, publication
precedes the increment and hence the mask scan. The waiter either left
already or receives a device IPI that stays pending across halt admission.
If the scan misses registration, the last check sees the change. On UP a
local interrupt stays pending through masked admission. Each retry repeats
the check. The hosted IRQ model enumerates the 126 merges of five waiter
steps and four producer steps without a timer interrupt.

The boot loop samples its housekeeping sequence after draining and before
audio, network, storage and console service. Each completed handler snapshot
advances both its line sequence and the housekeeping sequence. This covers
a remote completion even if a later scheduler turn consumed the original
work mark. `idle_until_interrupt()` checks the saved sample. A remote top half publishes
the pending line and posts CPU 0. This prevents a halt or kicks CPU 0
if it has committed to sleep. A secondary can also drain the line at
its next step. Before runtime admission it drains only while it can
take the kernel lock.

Only a bottom half reporting new
records from a leased input device through its own binding posts seat work.
The first remote post of a burst sends a device IPI. CPU 0 checks for
pending seat work before halting. The marks schedule service. The oldest
readable record supplies the IRQ or poll origin for a reader wake.
Lease changes use thread attribution
([display and input](display-input.md)).

Construct a `DeviceCompletion` from the device binding before the first
probe of each request. Use its `interrupt_mode()` to select the initial
path and `wait(deadline)` for the sequence wait and drain. Recheck on
return. Refusal switches only this request to polling.
After success `count_device_wait(completion)` uses the binding's kind and
the effective mode once. Immediate readiness on a live binding counts as
interrupt completion. After IRQ retirement it counts all completions
as polled, including the final storage FLUSH on a still-bound line.
`record_timer_latency()` records how long after its programmed expiry each
timer interrupt was observed, for the
idle wait's tick and the tick that preempts user code
(`time::LatencyHistogram`, `ok/time/latency_histogram.hpp`). A timer lock protects recording and
copying each histogram. The sample count and buckets use 64 bits on every
profile. Sampling stops at the maximum count. Percentiles split the rank
calculation before multiplying and use the private copy. Network reports
snapshot TCP and UDP waits under the service gate and transmit counters
under the nested stack lock. Output follows lock release. The interrupt
report prints both as `OK_IRQ_COMPLETIONS` and `OK_TIMER_LATENCY`. With
secondary CPUs started (a CPU parked by hotplug still counts) it ends with `OK_SMP_IRQS scope=hardware
cpuK=<top halves run>:<lines drained>:<interrupt waits> ... routes=<line>@<cpu>,...`.
The report opens with `OK_EXT4_LATCH scope=hardware site=... reason="..."`
once, on its first pass after an ext4 mount latched its sticky failure: the
site and Status message the filesystem recorded (see
[ext4 storage](ext4-storage.md)); the runtime reads the record, the fs code
does not emit.

On both x86 profiles, before the interrupt service starts, user entry on
the boot CPU saves the two 8259 masks, enables only the PIT and restores the
masks on return. After startup and on secondary CPUs, user entry leaves
both mask ports untouched, including when routing uses the 8259 fallback.

### x86_64: the I/O APIC

`arch::x86::PcMessages` handles direct messages and delegates wired lines
to `arch::x86::PcIrqChip` on x86_64 or the PIC on i386. When
`smp::discover()` finds the xAPIC page `boot.S` maps, it keeps the MADT's I/O
APIC entries and ISA interrupt source overrides (`boot::MadtInterrupts`,
`ok/boot/acpi.hpp`), on uniprocessor boots too. A malformed one (a short
entry, no address, a duplicate I/O APIC, an override of a bus other than
ISA, with reserved flags, of one IRQ twice or of two IRQs onto one GSI)
marks the description `rejected` and empty: the CPU map still parses, and the
chip keeps the 8259 pair. `initialize()` then picks the
I/O APIC whose GSIs start at 0, inside the uncached 2 MiB at physical 0xfec00000 that
`boot.S` maps, and masks every redirection entry. It masks both 8259s and the
boot CPU's LINT0 (no ExtINT any more), enables the boot CPU's local APIC and
delivers the PIT on the GSI the MADT moves ISA IRQ 0 to (GSI 2 on QEMU),
always to the boot CPU. Without such an I/O APIC it keeps the 8259 pair on
the boot CPU, as i386 does.

Line N is GSI N on vector 32 + N (`execution.S` has stubs for vectors
32..63, so 32 GSIs). Entries use fixed delivery and a physical xAPIC id;
trigger mode comes from the binding, polarity from the MADT (an override,
else ISA active high, else PCI active low). The CPU that took the vector
completes it with a local APIC EOI, which also clears a level line's Remote
IRR. `isa_irq_line()` (`ok/interrupt/platform.hpp`) and `pci_intx_line()`
translate an ISA IRQ through the overrides. The user trap path and the
kernel's waits (`halt_until_interrupt()`, `wait_local()` and the
`sti; nop; cli` window of `serve_local_interrupts()`) run top halves on any
CPU; a secondary's local timer in a kernel wait ends that wait.

The I/O APIC drops an edge that arrives while its entry is masked, so the
router leaves edge-triggered lines unmasked in the top half on this chip
(`loses_masked_edges()`): an edge during the bottom half makes the line
pending again and its handlers run once more. At the two-pass limit a
drain leaves a further edge pending and posts CPU 0 again. Level-triggered
lines are masked as on the other chips.

## Device IRQ ownership

A playback module owns a stable `DeviceIrq<DeviceWait::audio>` and binds it
under the kernel lock during probe. Removal runs under the audio gate on
device loss or shutdown, or the kernel lock during unattached teardown.
The binding uses the board's usual routing and leaves other handlers on
a shared line intact. The driver must first mask its source or establish
reset. Playback removal refuses a local snapshot and bounds retries for a
remote snapshot. Failure retains the binding, callback and module pin.
The loader counts the driver function, context and binding.
Queries of bound lines take the same router lock as removal.
Playback interrupt handlers acknowledge and post without taking the audio
gate or a block request gate.

## Device event sources

`EventSource` names what the kernel loop serves for devices: the console, the
kernel's input devices, the network link and optional audio playback. A driver whose line is bound
calls `drive_events()` once; its bottom half then posts the source and the
loop serves it after a post. The first network pass samples the ring for
initial credit even on an already bound line. Later passes without a post
skip RX. If the UDP send queue remains blocked they reap TX completions
and retry the queue. This counts as a poll wake and creates no device
event. Protocol deadlines alone require no ring access. A consumer that
stops before the source is empty (a one-byte console step, the Ethernet
receive budget) posts it again.
An undriven source, before the service starts or without a bound line, is
polled on every pass. A driver's `driven` flag is stored with release and
read with acquire ordering. Each CPU counts its own posts in its
`CpuInterrupts` record with interrupts masked, because a secondary CPU's
bottom half and the consumer can post at the same time without a common lock;
`event_statistics()` adds the CPUs up. The counts are for the report: only the
posted flag decides whether a source is served.

The UART receive rings are one
`ConsoleRing` (`src/interrupt/console_ring.hpp`) on every profile: the
handler fills it, and the console is read outside the handler only to refill
a ring that overflowed. Both paths serialize bytes, FIFO access, backlog
and receive masking under one device lock. Whichever refill drains the
FIFO unmasks reception. Notifications follow lock release.

A playback driver can use `EventSource::audio` to coalesce completion
notifications (see [audio](audio.md)). The outer loop retains a local retry
if the playback gate is busy. DRAIN vetoes idle and checks time without
synthesizing device posts. The loop continues to accept local IRQs. The
optional audio counters appear in
`OK_IRQ_EVENTS` only when driven or polled.

A completion and a repost can run simultaneously on different CPUs. Each
CPU counts its own posts, served passes and polls. The report sums
64-bit event totals on read, so a live snapshot can span several posts.
Concurrent posts set one pending bit per source. The consumer exchanges
that bit before checking the driven flag to acquire a racing first post.
Every post also marks CPU 0's return work before the wake decision. This
includes a coalesced post in a new turn. CPU 0 clears the mark at runtime step entry before
checking sources and tests it again before entering idle. Polled playback
retains a maintenance deadline.

`sched::WaitRegistration` records the `WakeSource` that completed a wait:
another thread, a timer (every timeout), an interrupt-driven device event, or
a polled device. Console reads, poll/select on the console or a socket, TCP
waits and UDP receives made ready by device data take the source of that
device's events (`event_wake_source()`). A UDP poll wake for transmit
space retains the source of the change. A TX-only pass counts as a poll
wake even on an IRQ-driven link. A pass serving a network post on that
link counts as an interrupt wake. The scheduler counts ready and timed
out waits by source. `OK_IRQ_EVENTS` reports each event source as
`driven:posted:served:polled` and the wake counts. The driven flag is
published with release ordering and read with acquire ordering. Reports
sum 64-bit per-CPU event totals. On 32-bit profiles a sequence counter
protects the carry between the two owner-written atomic words. A live report can span concurrent posts.
After producers stop, every driven post counts, even when several posts
shared one wake. See `docs/qualification/PLATFORM_INTERRUPTS.md`.

## Interval timers

Linux processes' `ITIMER_REAL` and POSIX timers (`src/user/runtime/timers.cpp`)
can expire on the CPU selecting their owner. The housekeeping pass
also serves due keys for parked processes. Both recheck the row under
signal exclusion and the owner lock before publishing an expiry.
CPU 0 includes due process keys in its idle deadline. Local CPU clocks
and RLIMIT_CPU bound the running owner's PC shot. The interrupt requests
a fresh sample and the signal queues handle notification. See
[Linux interval timers](../abi/linux-timers.md) and the
[progress guarantees](../qualification/CPU_TIMERS.md).

Housekeeping samples monotonic time again after device service, immediately
before checking the thread deadline tree and partitioned process
timer queues. Process timers use that sample. A finite
`rt_sigtimedwait` samples once under the kernel lock and signal gate at
resume, after any CPU that expired its key. A matching pending signal
still takes precedence over timeout. CPU 0 checks again
before idle so a deadline crossed during selection gets another pass.

CPU 0 publishes an idle window before reading the scheduler and module
timer heads and the [network deadline](network.md#idle-and-packet-work).
It passes the earliest monotonic deadline to the interrupt wait.
An earlier remote head cancels the window and sends one kick after
the queue lock is released. Further arms share that wake. A clock setting
also forces a new pass for realtime projections. A kick after the final
check stays pending for the masked wait. UP kernels omit the remote
compare-exchange and keep local cancellation. Legacy line waits retain
a watchdog. A request can supply its own absolute deadline instead.

CPU 0 rechecks kernel task and RCU work after publishing the window.
A remote RCU kick cancels admission and sends an IPI even when no
deadline moved. Each halt attempt enters RCU idle, including retries
after a spurious wake. The wait resumes RCU on return even if a final
clock or work check refused the halt. See [kernel RCU](rcu.md).

Idle converts the same raw counter it uses as the comparator origin.
On AArch64 and RV64 a later sample on another CPU advances the shared
monotonic floor only for software time, including the final expiry check.
It cannot shorten the interval added to an older counter reading.
ARM writes the absolute physical compare register, RISC-V writes
`mtimecmp` and Malta writes the low 32 bits of the target to CP0 Compare.
The BookE and LoongArch countdowns subtract elapsed counter ticks just
before loading. LoongArch uses the architecture interrupt save and restore
operations on every exit. Only the hardware load rounds up to the timer
quantum. The expiry check uses the original end.

Idle has no periodic reload. A routed device interrupt, IPI or programmed
one-shot ends sleep. A spurious wake retries admission. The free-running
counter measures elapsed time across sleep. Only Malta needs a sample
before its 32-bit Count wraps. Long finite deadlines may need multiple
hardware arms. The loop reselects the earliest deadline on each pass.

| Boot CPU | Finite deadline | No deadline |
| --- | --- | --- |
| aarch64, arm32 | Absolute physical compare | Disable CNTP |
| rv64, rv32 | Absolute CLINT compare, split write on RV32 | Maximum compare, MTIE clear |
| loongarch64 | TCFG up to 0xfffffffc ticks | Only HWI0 enabled |
| mips, mips64 | CP0 Compare up to 0x7fffffff counts | Half-wrap guard, about 13.4 s at 160 MHz |
| ppc | BookE decrementer up to 0x7fffffff ticks | Decrementer interrupt disabled |
| i386, x86_64 | LAPIC or PIT one-shot as below | Disarm both |

On every profile a polled console, input or attached playback device,
a leased or retiring display or the hotplug test can require service
within 10 ms. The rescue loop also honors device polling. The network
and storage services supply their own deadlines. An earlier target wins.
An idle secondary waits for a routed line or IPI. CPU 0 owns shared
deadline service and wakes CPUs for runnable work.

A spurious wake retains the absolute target. BookE, LoongArch and
Malta check the counter after programming and return to service if
the original count has elapsed. This covers a missed Compare match or a
decrementer expiry erased by the status clear. For a software deadline,
BookE and LoongArch retry loads spanning more than 10 µs, each time
subtracting a fresh counter reading from the same end. Three slow loads
return to service. User entry and legacy driver waits retain their
watchdogs. Without a usable clock a finite idle deadline refuses sleep.

### i386 and x86_64

The boot CPU checks CPUID and the enabled xAPIC base before touching
MMIO. It measures the divide-by-16 LAPIC countdown once against the
calibrated TSC. A 2 ms window that a busy host disturbed is retried with
windows of up to 32 ms, for about 100 ms in all. Every CPU starts with
vector 0xef disarmed, including APs
after their TSC handshake. Relative counts avoid mixing a corrected TSC
with a raw per-CPU comparator. CPU 0 can run on PIT channel 0 alone
(mode 0, IRQ0 via the PIC or the MADT override). A secondary needs a
working local APIC. Standalone execution probes still exercise IRQ0.

Idle takes the earliest absolute deadline. A CPU with no work or deadline
can halt indefinitely. User entry also checks local competitors. CPU 0
includes the scheduler, module and storage timers, network, device and
deferred work. Competition, polled services and legacy device waits retain a
10 ms service bound. A deadline already due gets another kernel pass
before idle. User entry has a 10 µs minimum countdown for forward progress.

Counts round up and saturate at the hardware limit. CPU 0 also programs
a later PIT edge for a finite LAPIC wait, limited to 65,535 counts
(about 54.9 ms). Long waits can therefore take several arms. A secondary
with a finite arm requests a shared check from CPU 0 after 20 ms.
An active owner then receives a kick. There is no periodic reload.
The final masked check can refuse HLT. Idle and standalone probes cancel
on return. During a managed step a syscall can keep the same absolute shot,
including a disarmed timer with no deadline. A repeat still advertises
user entry on the work word. A post forces reconsideration, and a changed
target or limit replaces the shot. A relative limit runs from the first
arm. Firing, leaving the step or taking a different trap ends reuse.
Expiry still checks monotonic time, including after an early, duplicate,
stale or delayed interrupt. Latency samples use elapsed TSC cycles past
the requested interval. See [tests and limits](../qualification/PC_DEADLINES_USER_CLOCK.md).

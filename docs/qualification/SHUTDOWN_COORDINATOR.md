# Shutdown coordinator candidate

The native power UAPI connects the original PID 1, distribution storage
owner and platform terminal backend. Guest shutdown and restart still
require qualification with the matching distribution SDK.

`ShutdownCoordinator<Services>` uses static dispatch and fixed storage. Its
adapter is a trusted Kernel runtime owner and must outlive the coordinator. The
original native PID1 identity binds once to a runtime address, nonrepeating
runtime incarnation, process ID and original leader TID. The runtime adapter
must establish native personality, actual caller/scheduler identity, a live
single-threaded group and all six root IDs; callers cannot supply those facts
through UAPI. Incarnations must not repeat while any ticket can exist, including
reconstruction at the same address. Tickets bind this identity, coordinator,
generation and immutable action. No reset or cancellation reopens a lifetime.

PID 1 may run on any CPU. PREPARE and COMMIT validation execute there
under the BKL. Capability callbacks must avoid boot-local state. The
network gate covers extension and native module probes. Storage and
entropy snapshots need their own gates. Only CPU 0 advances shutdown.

PREPARE performs read-only capability and exact-owner admission before services
retire. Unsupported preflight returns to idle without publishing an action. A
repeat PREPARE for the prepared action returns the same ticket; conflicts fail.
COMMIT reauthenticates the caller, checks service and child quiescence and
queues cleanup under the BKL. The ownership report may take the signal gate,
so validation finishes before COMMIT takes the network gate to close admission.
Repeated queued COMMIT acknowledges the same ticket without executing callbacks again.

The outer boot loop must observe the queued latch before network, GUI, module
supervision or native dispatch. `check_outer_boundary` must prove that the entire
previous native step returned. A service-stack check and zero active entry slots
alone are insufficient: native syscall dispatch also runs there while its
caller references remain live. A noncopyable `NativeShutdownBoundary` can only
be minted in the actual desktop loop. The loop checks before polling and again
immediately after the entire native step returns, before input or GUI work.

COMMIT publishes pending under the network service gate. A poll already
inside finishes first. The committing CPU drains accepted frames under
that gate with a finite TX-only budget. It then posts CPU 0's return word
and sends one device IPI if remote. An acknowledged retry does neither.
See [network shutdown](../modules/network.md) for loss counters. A clean
marker attests storage retirement and does not guarantee datagram delivery.
The next poll refuses under that gate. The loop
checks pending again at storage housekeeping and kernel task admission.
The boot CPU finishes any admitted work before reaching the boundary.

At the committed outer boundary, once native steps have left, the native
adapter stops periodic storage housekeeping and drains its checkpoint
through the filesystem before the driver's second preflight. The driver's
request deadline bounds the wait; the kernel adds no limit of its own. A drain
error fails the boundary and prevents sealing. CPU 0 still dispatches the
committed action once with `clean=0`.
An uncommitted reservation or refused request leaves housekeeping active.

Advancement then revalidates capabilities, closes admission,
stops producers, retires native owners, drains scheduler/VFS resources and seals
storage, in that order. Each callback must be bounded and consume its owners at
most once. Any advancement failure records its exact phase and first status,
counts that stage and its dependent stages as abandoned, skips unsafe
cleanup and dispatches the committed action once with clean=0. No later
request retries cleanup. A refused request has no terminal action. Action consumption rechecks the outer boundary and succeeds once.
`ready_action()` is diagnostic readiness, not evidence of platform execution.
No coordinator operation calls debug-exit, halt, reboot or poweroff.

The legacy `Kernel::request_power_action` now rejects invalid enum values and
returns unsupported for every valid action. The desktop loop has no enum-to-
platform consumer. Diagnostic boot/test/runtime-failure exits remain separate.
The typed internal handoff consumes the coordinator action once. HALT holds the CPU on every profile. REBOOT and POWEROFF use the platform
control discovered at boot on all ten (`docs/modules/platform-power.md`) and
are refused at PREPARE where discovery found none. Debug-exit is never a
clean platform action.

## Mount admission

A distribution must override all three KernelExtension storage methods.
The standalone kernel has no extension and refuses PREPARE.
The capability hook checks stable boot ownership,
durable-root support and transport capabilities while writes continue.
Use the filesystem and block request gates for any mutable snapshots.
Leave namespace and queue idleness to the full preflight after the step
drain, which must repeat the ownership and capability checks.

`VirtualFileSystem::preflight_owned_mounts` compares the complete attached mount
inventory against exact issued handles, paths, provider/RAM kinds and covered
parent handles. It rejects active namespace operations, unknown or borrowed
attachments, duplicate/stale/foreign handles and ownership mismatches. It calls
no provider, acquires no retained path and consumes nothing. Detached entries
are history and are excluded from the active inventory.

This snapshot is not an admission barrier or drained-owner certificate. The OS
must bind its original `JournalRoot` and original root and `/run` handles; Kernel
must stop every producer before a final snapshot and resource retirement. The
one-way seal sequence remains `/run` detach, root detach and the original
provider's `freeze_clean`. A detach failure may already have consumed references
and must remain sticky. Persistent sync alone does not clear recovery state.
The block transport stays usable until the seal's final checked FLUSH, then
closes request admission and performs a checked one-shot reset. Static DMA
storage remains retained even after a failed reset. Entropy is revoked and its
original singleton reset during producer retirement.
The distribution must implement capability, transmit idle, final preflight
and producer stop. Missing overrides leave the extension abstract.
Exercise both storage and extension hooks together with
live requests and again after they drain. Check the producer inventory and original entropy source without
requiring an idle RNG. The network gate protects the NIC only. Use the RNG
request gate for any mutable entropy state. Repeat the checks and require
idle queues in `shutdown_preflight` after the native step drain. Only NIC
transmissions the drain gave up may remain, until the stop's checked reset.

The native loader checks every live owner separately from built-in modules.
Its final check freezes device publication and references. After IRQ retirement
a failed one-shot module stop blocks storage seal, including for a seat device
whose lease has already ended. See `docs/modules/native-module-loader.md`.

An active link pass, TCP owners, a retired link and undeclared GUI,
module or driver owners refuse shutdown before quiescence. A configured
link can have idle or closed UDP sockets and queued datagrams at PREPARE.
The extension answers for its NIC (`docs/modules/network.md`). The
initial product admission also requires application windows to be closed; their
modeled user process records do not establish a native service quiescence proof.

`shutdown_reference_status` separately checks all RAM reference counts against
only VFS-owned mount holds, including detached history, and refuses namespace
waiters/socket paths or a historical failed detach cleanup. The original provider
checks its own external references during `freeze_clean`; a mount inventory
snapshot alone grants neither proof.

## Validation scope

The hosted desktop loop checks the earliest timer and network deadline,
immediate retry for a blocked FIFO, and a remote COMMIT during idle admission.
The hosted coordinator model includes identity/credential refusals, foreign and
stale tickets, reconstruction at the same address, unsupported preflight,
commit enqueue/idempotence, callback reentrancy, exact ordering and every failure
phase. Its successful fake callbacks certify only mechanism behavior. The
hosted native power dispatch model also checks pending, failed and stalled
periodic tickets against a storage preflight that refuses outstanding I/O. The
reachable Debug refusal point tests the actual legacy Kernel request without
retiring the test kernel. The hosted power dispatch runner
(`scripts/test_native_power_dispatch.py`) calls
`tests/host/run_power_boundary_tests.py` to execute the product desktop
loop with stubs. It checks both `clean=0` and `clean=1` for halt, reboot
and poweroff at both boundaries, plus failure and legacy action refusal.

All ten architecture selections in hosted VFS tests remain hosted selections.
Freestanding Debug/Release compilation and standalone QEMU debug boot are
separate evidence lanes. None proves native process retirement, a clean guest
disk, synchronized halt, reboot, poweroff, physical execution or SMP behavior.

## Native ownership and admission

The runtime binds the original init only after successful startup, with a
nonrepeating boot lifetime identity. The caller is resolved from the canonical
running PCB/TCB; native personality, original leader, one live thread and all six
root IDs are checked again. PREPARE checks the caller's entry and the
platform, producer and storage capabilities while services may still execute.
COMMIT checks for reaped children and departed groups before checking for
a remaining display seat lease, pending device retirement or compositor
revocation and inspecting backend frames, quarantine and
continuation ownership. The adapter rechecks that quiescence at the outer
boundary before closing admission. A seat lease must be released even when
PID 1 owns it. Producer verification checks the rescue console descriptor
after native retirement and again before sealing storage.

Native retirement runs the real `finish` path for the original init; it does not
substitute record deletion. Its report covers backend address-space tables,
entry stack leases/quarantine, VM/mapping pages, shared-file references, object
pool pages, syscall origin borrows, VFS continuations, waits and signal owners.
Backend orphan owners and previously contained cleanup errors refuse admission.
After scheduler resource drainage, the runtime releases unlinked files
with no other references. It retries the remaining
[mapped file writes](../modules/ext4-storage.md#mapped-file-io) once and
runs their barriers before checking shared and page ownership. If the
only remaining failures for a file are ENOSPC or unsupported writes,
ext4 sets and flushes `needs_recovery` before the runtime reports the
loss (`OK_STORAGE_LOST`) and releases those pages. Failure to persist
the flag holds the action. A successful `freeze_clean` ends the mount without
a clean mark and the kernel prints `OK_SHUTDOWN clean=0 action=...`
before power dispatch. Any other write or barrier error holds the
action even if ENOSPC or an unsupported write came first.
Only pages in the mapping index without an alias are released, so a frame
or pin with any other owner still refuses. A quarantined mount (device or
metadata I/O error) still fails the seal and holds the power action.

The ObfuscationOS storage owner must check `durable_report().data_lost`
after a successful freeze. If set, it must print `state=data_lost` on
`OK_STORAGE_SHUTDOWN` and, on the recovery image, `OK_RECOVERY_SHUTDOWN`.
Reserve `state=clean_sealed` for a successful freeze without loss. Later
barriers preserve the recovery flag after a loss and the final freeze
explicitly sets it.

Kernel service entries and module/driver/scheduler admission are closed once.
Cleanup can release owners but cannot restart supervision or issue new scheduling,
process/thread creation or descriptor acquisition. After COMMIT, secondary
passes skip IRQ drains and runtime entry. A step already admitted checks
the latch again after picking a thread. It vacates the CPU slot before
resuming a syscall or entering user mode if COMMIT requeued the leader.
CPU 0 closes step admission and
allows up to two seconds or one million rounds for active steps to leave. A successful scan remains
valid for that CPU because admission never reopens. A late remote guard
cannot pass the close check. Later boundary and retirement checks still
test the caller's guard and all active entries.
CPU 0 waits for a park acknowledgement
from each started secondary through the hotplug backend before closing local
interrupt delivery. A timeout or missing acknowledgement fails shutdown before
producer reset. On failure the boot CPU publishes abandonment and wakes
secondary loops to park without another wait. Shutdown diagnostics stop
waiting for a stalled UART after a bounded number of register reads.
With IRQ drains and device waits closed, the block driver must
poll completions through the seal's final FLUSH. Hosted checks of the pending
flag and drain refusal do not exercise controller delivery or secondary park.

The ARM and RISC-V virt boards and LoongArch own rescue Virtio input
queues outside the module loader. Both probes require reset registers for
live queues. After IRQ retirement CPU 0 writes zero to each transport
status and requires zero readback within 65536 samples per device. Both
resets run even if the first fails. Failure retains the static queues and
prevents producer certification and a clean storage seal.

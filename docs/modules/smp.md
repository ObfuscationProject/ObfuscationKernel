# SMP

The scheduler-facing `ok::smp::CpuTopology` records boot, starting, online,
halted and offline CPUs. Hotplug follows the atomic `CpuRecord::state`,
which also distinguishes `admitted`, `joining` and `stopping`. The kernel
starts with the boot CPU online. Secondary bring-up
publishes the CPUs it discovered and the ones that came online
(`Kernel::publish_cpu_topology`). x86_64, aarch64 and rv64 include
secondary startup in every kernel. i386, rv32 and arm32 opt in with
`--smp32=y` or a `--qemu_smp` value above one. The default 32-bit
build keeps the UP lock and execution paths. The other four profiles
remain UP. `max_cpus` is 16. Xmake accepts `--qemu_smp` values from
1 through 8 and defaults to 1.

All six SMP backends use the same admission, IPI, user-window and
shutdown protocols. The architecture-specific details are in
[i386](../arch/i386.md), [rv32](../arch/rv32.md), [arm32](../arch/arm32.md)
and the sections below. See [32-bit checks](../qualification/SMP32.md),
[bring-up](../qualification/SMP_BRINGUP.md) and [lock order](locking.md).

`TopologyMode` describes the CPU topology policy:

- `single_core`: only the boot CPU is expected online.
- `symmetric`: multiple equivalent CPUs are available.
- `numa_aware`: CPU records carry NUMA domain placement for future allocators.

`SpinLock`, `ScopedSpinLock`, and `PerCpu<T>` provide the minimal primitives
needed by shared kernel modules without dynamic allocation. `SpinLock` is an
unranked leaf lock: test-and-test-and-set, pausing with the architecture's
`spin_pause` hint while it waits.

## CPU primitives and ranked locks

Every `NativeInstructions` profile provides `save_and_disable_interrupts`,
`restore_interrupts`, `spin_pause` and `cpu_index`. The save returns the mask
state at the kernel's privilege level (x86 IF, AArch64 DAIF.I, ARM32 CPSR.I,
RISC-V `mstatus.MIE` because the kernel runs in machine mode, LoongArch
CRMD.IE, MIPS Status.IE, PPC MSR[EE]) and restore re-enables only when that
state was enabled. Hosted builds save 0 and restore nothing. `cpu_index` is 0 on
profiles that run UP; AArch64 reads the logical id from the per-CPU block
`TPIDR_EL1` names (below). `ok::smp::current_cpu()` (`ok/smp/cpu.hpp`) returns
it. Hosted model tests instead set a thread's CPU with `ScopedHostedCpu`.

`RankedSpinLock<LockRank>` (`ok/smp/lock.hpp`) records its owner as CPU + 1. A
CPU takes ranked locks in strictly increasing `LockRank`. The ranks, their
classes (class B serving gates below rank 30, class A spin locks from 30 up)
and what each protects are in [locking](locking.md).

`RankedSpinGuard` masks interrupts before acquiring and restores them after
releasing; `RankedSpinLock::Guard` is for callers that already masked them.
Debug kernels define `OK_LOCK_DEBUG`, which keeps a per-CPU record of up to
12 holds and reports these violations to `lock_rank_violation`: a rank not
above every held rank, a self-deadlock (reported before spinning; `lock()`
returns without the lock and its matching `unlock()` leaves the outer hold in
place), an unlock by a CPU that does not own the lock, an unlock out of LIFO
order, and nesting past the record. A successful `try_lock` is order checked
and recorded like `lock()`; a failed one records nothing. A gate that is not a
`RankedSpinLock` (an owner word under an unranked lock) records its hold with
`lock_debug_may_wait`, `lock_debug_hold` and `lock_debug_release` after it
refused same-CPU reentry itself. `lock_violation_handler` is null by default,
so violations are only counted per CPU; the native runtime installs a recorder
that keeps the first one per CPU. Release builds compile the checks out.

Every CPU has a mode word (`cpu_modes`), written only by that CPU:
`BKL_HELD` (holds the kernel lock), `SPINNING` (waits), `KERNEL_WORK` (its
kernel-lock stretch serves work), `KERNEL_FREE` (runs step or syscall work
without the kernel lock), `TOP_HALF` (runs an interrupt top half) and
`WINDOW` (walks user translations inside a kernel window). Bit 2 marked a
kernel section until smp-scaling WP7c deleted them and stays unused.
`SpinningScope` sets `SPINNING` for the duration of a wait and counts it; a
nested scope leaves the outer bit alone. Contended lock waits, gate and
position-lock waits, the interrupt-serving relock and `wait_for_interrupt()`
halts that keep the kernel lock all run inside one. `spin_service`, installed
by the runtime where device lines reach secondary CPUs, lets a gate wait or a
free call's device poll serve the CPU's pending interrupts.

`scripts/test_smp_locks.py` is a hosted model suite (scope=model) where host
threads stand in for CPUs; it covers the ranks, the `try_lock` and `lock_as`
order checks and the gates. The debug test point `smp/ranked-lock-order` takes two
ranked locks on the boot CPU only. Neither shows AP startup, IPIs or hardware
SMP execution.

## CPU discovery

`ok/boot/cpu_topology.hpp` defines `CpuTopologyMap`, a constant-initializable
record of up to `smp::max_cpus` firmware-described CPUs (hardware id, enabled,
boot), the start mechanism the description supports and, when there is none,
the reason the platform must run UP. Parsing never starts a CPU.

- `parse_fdt_cpus` (`ok/boot/fdt.hpp`) reads `/cpus` (one or two address
  cells, zero size cells), each `device_type = "cpu"` child's `reg`, `status`
  and `enable-method`, `timebase-frequency` and a root-level PSCI node. The
  caller names the binding with `FdtCpuFlavor`. Arm selects `psci_hvc` or
  `psci_smc` only for PSCI 0.2/1.0 with an `hvc`/`smc` method and when every
  enabled secondary names `psci`; `cpu_on` defaults to the SMC64 id. RISC-V
  selects `riscv_msip` (M-mode release through the CLINT) for two or more
  enabled harts. The FDT header's `boot_cpuid_phys` marks the boot CPU when it
  names an enabled CPU.
- `find_acpi_rsdp` and `parse_acpi_madt` (`ok/boot/acpi.hpp`) read physical
  memory only through a `PhysicalReader` (function pointer plus context), so
  hosted tests supply synthetic memory. The XSDT is preferred for revision 2+
  RSDPs; root and MADT checksums and every length are checked against the
  reader's window. Enabled local APIC and x2APIC entries are present CPUs,
  online-capable ones are recorded disabled, others are skipped. Two or more
  enabled CPUs select `x86_sipi`; the caller identifies the BSP with
  `mark_boot_cpu`. Given a `MadtInterrupts` record it also keeps the I/O APIC
  entries and the ISA interrupt source overrides; a malformed one marks that
  record rejected and empty while the CPU map still parses
  (`docs/modules/interrupts.md`).

UP reasons are `single-cpu`, `psci-absent`, `psci-0.1-unsupported`,
`psci-method-missing`, `psci-method-unsupported`, `enable-method-not-psci` and,
from `mark_boot_cpu`, `boot-cpu-not-described`. A start method is usable only
once `boot_known` is set. More CPUs than `max_cpus` set `truncated`; the FDT
parser keeps the boot CPU in the map. `scripts/test_cpu_topology.py` is the
model suite; with `--qemu-dir` it also checks DTBs dumped by QEMU virt.

## AArch64 secondary CPUs

`src/arch/arm_common/start.hpp` discovers CPUs from the device tree the boot
handoff kept (it must lie in the identity-mapped RAM 0x40000000-0x80000000),
with the PSCI conduit `/psci` names: `hvc` on plain QEMU virt, `smc` with
`virtualization=on`. With two or more CPUs it requires PSCI_VERSION 0.2 or
later through that conduit; a UP boot never calls the firmware. The boot CPU is
its own `MPIDR_EL1 & 0xff00ffffff`. The OK_SMP method is `psci-hvc` or
`psci-smc`.

`start` fills a `SecondaryStart` block (`secondary.hpp`: stack, per-CPU block,
MAIR, TCR, VBAR, CPACR, the kernel TTBR0, a fixed SCTLR of M, C, I, SA, SA0,
nTWI, nTWE and the ARMv8.0 RES1 bits, the C++ entry and the logical id), cleans
it to the point of coherency and issues CPU_ON with that block as the context.
`ok_aarch64_secondary_entry` (`boot.S`) masks DAIF, leaves EL2 through the same
`DROP_TO_EL1` macro as the boot entry, sets SP and `TPIDR_EL1`, and enables the
MMU before it touches any shared object; BSS is never cleared there.
In `ok_smp_secondary_main` the secondary waits for admission. Once it claims
`joining`, `setup_local` resets the banked GIC state and records the GIC
interface number (the banked `GICD_ITARGETSR0` byte).

IPIs are SGI 1, written to `GICD_SGIR` with the target's interface bit after
`dsb ishst`; the receiver completes the full IAR value before it drains the
reasons. Each CPU's local timer is its banked CNTP (PPI 30): the execution
backend re-arms it per user entry. `wait_local` disables it before WFI.
Device SPIs are routed to any online CPU (below); `ok_interrupt_tick()` and
`record_timer_latency()` run on CPU 0 only. Another CPU's timer reports
`TrapKind::timer` through `local_tick()`, and an IPI in user mode reports
`TrapKind::interrupt` on every CPU.

The execution backend keeps each entry's state (resume SP, entry stack top,
active frame, kernel SIMD area, `executing`, last trap) in a 64-byte aligned
`CpuBlock` that `TPIDR_EL1` names; `execution.S` reaches it relative to that
register. `boot.S` sets CPU 0's after clearing BSS and `initialize()` sets it
again for runners without that path. Only CPU 0 has the unowned diagnostic
entry stack; a secondary enters user code only through `enter_owned`.
`remap()` and `update_space()` clear leaves before changing frames or switching
between write and execute. They call `quiesce_root` before installing the
replacement. Code cache maintenance uses `ic ialluis` after writable windows
close. Tables left empty by a successful update stay with the space.
User entries run under per-CPU ASIDs (see "User TLB tags"). The only broadcast
`tlbi vmalle1is` is the one in `initialize()`.

## Bring-up

`ok::smp::start_secondary_cpus` (`src/smp/bringup.cpp`) runs once on the boot
CPU, after the debug suite or right after kernel boot in release mode. It
discovers the CPUs through `ok/arch/smp.hpp` (each SMP profile's
`src/arch/<arch>/smp.cpp`; `src/arch/smp_stub.cpp` elsewhere). With more than
one, it initializes the execution backend and clock early, gives every enabled
secondary 256 KiB of frame-allocator stack and starts it. A secondary counts
online once `ok_smp_secondary_main` has validated the hardware and logical
CPU identities, joined RCU and acknowledged startup. The boot CPU then sends
each secondary an IPI and waits for it. Before `OK_TEST_PASS` it prints

```
OK_SMP scope=hardware cpus=<discovered> online=<online> ap_start=<method> ipi=<pass|fail|unsupported> [reason=<token>] [tsc=<sync|adjusted|offset>]
OK_SMP_TLB scope=hardware asid=<bits|none> pcid=<on|off>
```

`reason=` names why fewer CPUs run than were discovered. A refusal of
`arch::smp::prepare_boot_cpu` leaves the boot CPU alone and the boot goes on.
A failure of the execution backend (`execution-backend`), the clock
(`boot-clock`) or the topology publication (`cpu-topology`) ends the boot
after the line and `OK_SMP_FAILED status=<message>`.

`tsc=` appears on x86 once a secondary started: the worst TSC
synchronization result over the online secondaries (below). When an SMP
build discovered more than one CPU, `OK_SMP_TLB` follows: the
narrowest user TLB tag width among the started CPUs (`none`: every user entry
flushes the user TLB) and whether x86 PCIDs carry the tags. A debug kernel
with CPU 1 online then runs the hotplug test point (`OK_SMP_HOTPLUG_BOOT`, see
"CPU hotplug").

`ok/smp/bringup.hpp` keeps the per-CPU `CpuRecord`s header-inline (state,
started and reported ids, stack bounds, IPI reasons, counters) with
`send_ipi`, `receive_ipi`, `local_tick` and the user-window protocol:
`begin_user(root)` and `end_user()` bracket the time a CPU may run user code
under a translation root, and `quiesce_root(root)` sends every other CPU in
such a window an IPI and waits until the window closed. After observing
an odd generation, the writer may see a cleared root or the next window's
root and skip the wait. Its acquire load pairs with the release store of
either value so the prior exit precedes reclamation. Backends publish
translation changes and quiesce readers before freeing the old backing.
`started_mask()` names
the CPUs bring-up started; `online_mask()` the ones online now. `send_ipi`
and `quiesce_root` never send to or wait for a CPU outside the online mask.

## x86_64 secondary CPUs

Discovery reads the ACPI MADT through the direct map (fw_cfg's CPU count
only bounds it) and marks the boot CPU by its own APIC id. A 16-bit trampoline
copied to physical 0x8000 takes each AP to long mode on a startup root, the
only one with a low mapping, and from there to the kernel root (INIT, 10 ms,
SIPI, a second SIPI only if it has not arrived). Every CPU has a per-CPU block
reached through `GS_BASE` with its own GDT, TSS, default rsp0 stack and IST
stacks for double fault, NMI and machine check. Ordinary CPL3 transitions
exchange GS with `IA32_KERNEL_GS_BASE` using `swapgs`. NMI and machine check
halt through GS-independent diagnostics at either privilege level.
The xAPIC page and the I/O APIC page are mapped uncached in the
boot tables. IPIs use vector 0xF0. All CPUs use the LAPIC one-shot at
0xEF, calibrated once against the TSC on the boot CPU (a failure leaves
one CPU, `reason=local-timer-uncalibrated`). A secondary
can remain halted without a timer. Opening admission posts to every
secondary. Once the interrupt service starts on
the I/O APIC, the 8259s and the boot CPU's LINT0 are masked and the PIT
reaches the boot CPU through its GSI; without a usable I/O APIC the boot CPU
keeps the 8259 and PIT (LINT0 ExtINT, LINT1 NMI).

### TSC synchronization

Before a started AP enters `ok_smp_secondary_main` it runs a handshake with
the boot CPU over its own cache-line channel (`src/arch/x86_common/start.hpp`, with
the pure decision logic in `tsc_sync.hpp`). Both sides read the TSC behind an
MFENCE. The boot CPU measures in 64-round ping-pong batches, up to 16 batches,
until the tightest round bounds the offset within 50 us; the estimate is that
round's midpoint, its error half the round's width. An offset beyond the error
plus a 100 ns slack is corrected through `IA32_TSC_ADJUST` when both CPUs have
it, otherwise (or when that did not verify) through a per-CPU offset the clock
read subtracts, and every correction is verified by measuring again. A CPU that
cannot be verified (no answer, an unanswered correction, a bound that stays too
wide, or a residual beyond the tolerance) is refused. Clock answers never
grant admission. The AP waits on the startup record before using the shared
clock. On failure `arch::smp::start_failure()` reports `tsc-absent` (no
CPU within 2 s), `tsc-silent` (an answer took over 100 ms), `tsc-loose`
(no round within 50 us), `tsc-refused` or `tsc-uncorrected` (`tsc::Failure`).
The first three depend on timing. On a loaded QEMU TCG host the two vCPU
threads are rarely scheduled together, and every round spans host scheduling
latencies. A user hotplug restart reports
the reason in `OK_SMP_HOTPLUG_FAIL` (docs/modules/sysfs.md).

The APs share one start block in the trampoline page. It names the APIC id it
was written for (stored as id + 1, so a cleared block matches no CPU), and the
trampoline compares that with the CPU's own CPUID initial APIC id before it
loads the stack, halting on a mismatch: a late AP never runs on another CPU's
stack or per-CPU block. A failed x86 clock handshake or a start cancelled
while still `starting` or `admitted` permits INIT through
`arch::smp::abandon()`. Once the target claims `joining` it may hold the
RCU coordinator lock. No requester resets it then.
On Arm and RISC-V only the target can park itself.

Each AP prints one line before `OK_SMP`:

```
OK_TSC_SYNC scope=hardware cpu=<n> result=<sync|adjusted|offset|unsynced> invariant=<0|1> tsc_adjust=<0|1> slack=<cycles> max_error=<cycles> offset=<cycles> error=<cycles> adjusted=<cycles> software=<cycles> residual=<cycles> residual_error=<cycles> tolerance=<cycles>
```

The x86_64, aarch64 and rv64 monotonic clocks convert the counter without a
lock and never return less than a shared floor (`SharedCounterClock`), the
highest value returned so far on any CPU: a CPU whose counter trails reads
the floor until it catches up. The 32-bit backends serialize reads and
conversion with the clock lock. The i386 SMP path applies each CPU's
TSC correction before conversion.

The debug-only option `x86_tsc_skew_test` makes CPU 1 rewind its TSC before
the handshake (`skew_test=tsc|software` in its line; QEMU TCG ignores the
`IA32_TSC` write, so the rewind goes into the software offset instead), and
`scripts/qemu_test.py --tsc-skew-test` then requires it to be detected and
corrected. `scripts/test_tsc_sync.py` is the hosted model of the estimator and
the correction decision.

## RISC-V harts

`docs/arch/rv64.md` describes the M-mode hart start: under `-bios none` every
hart enters `_start`; harts other than 0 park without a stack and are released
through their CLINT MSIP (`ap_start=clint-msip`), which also carries IPIs. tp
names the per-CPU block. rv32 SMP uses the same startup path with
four 32-bit mailbox fields per hart.

## User TLB tags

The 32-bit SMP backends use untagged translations. On entry and return
i386 reloads CR3, rv32 issues a full local `sfence.vma`, and arm32
invalidates the local TLB around TTBR0 switches. Writers clear an old
leaf and wait for the affected CPUs to close their windows, using IPIs
to interrupt user execution. Kernel copies hold a window over validation
and transfer. They recheck the current descriptor on each page.

On the 64-bit SMP backends each CPU can tag the user translations it caches.
Tag 0 is the kernel translation. The cache probes the last selected slot
first and compares both space ID and generation on a hit. A miss uses the
same search and rollover protocol. The [single-CPU backends](../qualification/SYSCALL_RETURN.md)
use separate rules.

- aarch64: ASIDs in TTBR0_EL1[63:48]. Each CPU sets TCR_EL1.AS from its own
  `ID_AA64MMFR0_EL1.ASIDBits`; an AP starts with 8-bit ASIDs and widens them in
  `prepare_local_tlb_tags()`, followed by a local `tlbi vmalle1`.
- rv64: satp ASIDs, with ASIDLEN probed on each hart.
- x86_64: 12-bit PCIDs. `load_cpu` sets CR4.PCIDE when CPUID.1:ECX[17] is
  set; the AP trampoline runs without PCIDE.

`src/arch/tlb_tags.hpp` keeps one 32-slot `TlbTagCache` per CPU. There is no
global allocator, and an entry needs no lock or handshake.

- Every space carries a `TlbSpaceTag`. Its generation advances under
  `spaces_lock` after revocation and before `quiesce_root`. AArch64
  and RV64 also advance it on installation for CPUs entering during
  the gap. On x86_64 a non-present entry supplies no cached translation.
  An insertion into an empty leaf needs no PCID generation change. A
  replacement still drains the old leaf before installing its successor.
- On rv64, publishing executable code also requires quiescence for additions.
  A hart that entered while a writable leaf was draining may have fenced
  before the last write, so a same-frame write-to-execute switch drains old
  writers first and then synchronizes instruction fetch. Adding data pages
  alone requires no quiescence.
- On entry, a cached tag at the same generation keeps its entries. A stale
  generation, or a tag handed to a new space, invalidates that one tag on that
  CPU before user code runs: `tlbi aside1` while TTBR0 still selects ASID 0
  (aarch64), `sfence.vma zero, asid` (rv64), a CR3 load without bit 63 (x86).
- When all tags are in use, the next new space starts a rollover: tags are
  handed out again from the first, each invalidated as it is reassigned.
- Exit returns to the kernel translation without invalidating. CPUs inside a
  user window are covered by `quiesce_root`; CPUs that ran a space earlier
  catch up at their next entry.
- Retirement closes the slot to entrants and drains active windows before
  table release. A dead space needs no generation change. Its leftover
  entries, including walk-cache entries, cannot be selected again. Reassigning
  the hardware tag to another space still invalidates it first.
- On ARM32, RV32, LoongArch, MIPS and PPC, editing an uncached space or
  changing only absent reservations preserves the current UP context.
  Eviction from the device cache can affect another space and still
  invalidates the cached match.
- Untagged CPUs (x86 without PCID, rv64 with ASIDLEN 0) flush the user TLB on
  every entry.

`scripts/test_tlb_tags.py` is the hosted model of the protocol. The x86_64,
aarch64 and rv64 native probes run a tag churn past a rollover and a remap,
and with two CPUs a secondary re-enters a space after a remap shootdown and
must see the new frame (`remote_remap=pass`).

## Device interrupts on several CPUs

SMP Arm (GICv2), RISC-V (PLIC) and x86 (I/O APIC) route each bound device
line to the (line mod N)-th online CPU, and a line follows a device waiter on
another CPU. Any CPU runs top halves from its user trap path, its idle wait and
while it spins for the kernel lock (`lock_kernel_serving_interrupts()`).
Bottom halves run on any CPU, with or without the kernel lock: a line's
handlers run on one CPU at a time (the router's running flag) and take only
ranks from `device` up (WP7a). A driver waiting for its device inside a
syscall on a secondary CPU can halt there until its line, an IPI or a
one-shot deadline. `wait_for_event` registers each CPU before its last
sequence check. A cross-CPU completion therefore either cancels admission
or sends an IPI, even after a different CPU drained the line.
A free syscall's driver that polls with interrupts masked calls
`smp::serve_while_polling()` on every pass, which serves the CPU's top halves. The global tick, `ok_interrupt_tick()` and the timer latency histogram
stay on CPU 0. `docs/modules/interrupts.md` describes the router, the wake
protocol and `OK_SMP_IRQS`. All republished IRQ work posts CPU 0 and
wakes remote line and any-line subscribers, even if the drain ran no
handlers. A retry leaves affinity unchanged.

Secondary idle on all SMP profiles leaves the local timer disabled.
A routed interrupt or an IPI for runnable work, RCU, shootdown, hotplug
or shutdown ends the wait. RV64 enables external wakes even if a hart
enters WFI before the PLIC starts. CPU 0 owns the shared scheduler
deadline during idle and while driving a module wait outside a task.
An earlier remote head cancels its admission window and kicks it.
Shutdown closes step admission and samples an exit sequence before each
scan. A departing step clears its active flag before signalling the wait.
The original absolute quiesce timeout still bounds the drain.

## The kernel lock and free kernel work

### The kernel lock

The kernel lock (`ok/smp/kernel_lock.hpp`, rank `big_kernel`) is a class B
lock taken only on the paths [locking](locking.md) lists: boot and CPU
configuration, modules and driver attach, mount topology, power and
shutdown, CPU 0's rescue loop and kernel GUI, the `smp_hotplug_test` knob,
and the syscalls still marked `bkl_required`. It is taken only through
`bkl_lock`, `bkl_try_lock`, `bkl_unlock` and `BklGuard`, which keep the
CPU's `BKL_HELD` bit and its `acquired`, `contended` and `done` counters.
`bkl_mark_work()` marks the current stretch as work (`KERNEL_WORK`): the
locked dispatch of a syscall, a user trap's locked resume, bottom halves, or
the boot loop's work. `done` advances at the release of a marked stretch, so
an idle CPU that takes the lock to scan counts as neither. Every acquisition
made for a thread asks whether a group transition froze its group
(`bkl_frozen_check`, spec 4.8) and, if so, goes to `put_prev` without
dispatching.

### Kernel-lock checks

Debug kernels check the lock's contracts (`ok/smp/kernel_work.hpp`), armed by
the runtime just before it admits secondary CPUs (`arm_bkl_checks`):

- `check_bkl(site)` marks state only a kernel-lock holder may touch: the
  scheduler entry points of process creation, fork, exec, exit and reap, the
  syscall origin and VFS stat continuation tables, and
  `syscall::Table::dispatch`. `require_bkl` is the same check in every build
  (`bind_platform_irq` refuses on failure). Delayed attachment through
  `bind_device_irq` requires the network gate for transmit and the
  binding's own request gate for block and entropy.
- `check_owner_or_bkl(pid, tid, site)` marks a thread's lease-indexed runtime
  records: the CPU that runs the thread touches them without the lock, any
  other CPU holds it.
- `SchedulerState::check_lookup` accepts the task table instead of the lock
  for `find` and `processes`.

They count `bkl_asserts`. `PosixService` counts a fall-back to the boot
resources during an armed dispatch for a user caller, and `occupy_cpu` counts
a CPU filling another CPU's slot. Release builds compile the annotations out
(except `require_bkl`).

### Free kernel work

The native step and every syscall whose `bkl_required` row is `unlocked`
(`src/user/runtime/dispatch_policy.hpp`) run without the kernel lock, in mode
`KERNEL_FREE`, on every profile. The step routes a newly trapped call
(`route_linux`, `route_native` in `src/user/runtime/entry.cpp`): free, held,
or a bail-out (an unlocked row a runtime check sends to the lock). Scalar
and vectored transfers use one task-locked thread count to choose both
the reference and the route. The pinned description identifies the
provider, including TCP streams on native reads and writes. Locked desktop,
seat and network handlers look up the slot again after taking the lock.
Free regular file calls run `free_file_call` with the caller's pin. Other
fresh free calls use the personality's ordinary dispatcher. Each kind of
shared state a free call reaches has its own [lock](locking.md).

- **Description position lock.** Each open description has an
  `ofd_position` lock, held across each offset-dependent read or write slice, seek
  and directory read together with its provider call, and around
  `F_SETFL` for append changes. All status flag readers and writers use
  the atomic word in `DescriptionFlags`. File reads and writes, including
  vectored calls, drop the lock between slices. A sleeping owner keeps
  the position across slices even on migration. Each read
  advances the offset only after copying out the entire chunk. The
  transfer uses the original pin even if another thread replaces the fd.
  No path holds two position locks.
- **File writer gates.** `write`, `writev` and `pwrite64` serialize on the
  underlying node or memfd across duplicates and independent opens.
  Linux `pwrite64` samples `O_APPEND` once and leaves the position alone.
  Other writers cannot split an append, including the prefix reported
  after a later copy fault. A fault before any progress returns `EFAULT`.
  Later faults return the completed byte count. Vector preflight can
  reject an inaccessible range before any transfer. Readers may see
  intermediate data. File syscalls for `truncate`, `ftruncate` and
  `O_TRUNC` opens on existing targets queue for the same writer claim.
  An open waiting for that claim keeps its reserved slot and unpublished
  description. During an exec drain, a missing `O_CREAT | O_TRUNC` target
  is looked up again after admission, before creation. Path truncation retains
  the resolved node, and descriptor truncation retains its original
  description. Mapped stores remain outside this ordering.
- **Provider gates.** One operation at a time per filesystem, across CPUs
  (ext4, journalled ext4, simplefs, FAT; rank `fs_provider`). The owning CPU
  re-entering gets `busy`; another CPU waits, marked `SPINNING` and serving
  its interrupts, then repeats its identity checks
  (`docs/modules/ext4-storage.md`). A scalar or vectored transfer through
  a node needs `concurrent_io()` to run free. A module file uses its own
  callbacks even when the description also holds a device node.
- **Device waits.** A free syscall waits like a kernel-lock holder and drains
  its own bottom halves. A driver that polls with interrupts masked calls
  `serve_while_polling()`, which serves the CPU's top halves in
  `KERNEL_FREE` mode.

A free handler that reaches state still under the lock before any side
effect asks for the whole call to run again under it
(`smp::request_locked_retry`); the step counts a bail-out.

Kernel sections, the earlier mechanism (one admitted Linux syscall body
with the lock released, pinned and committed under the lock), were turned
off in smp-scaling WP6 and deleted in WP7c, together with their drains,
admission digest and identity shadow (`SMP_SCALING_WP7C.md`).

### Evidence lines

Configure the kernel and its SDK with `--native_exit_reports=y` for guest
qualification that reads snapshots after a probe exits. This option defaults
to off in debug and release. It adds the frame, shared-file, COW, entry-stack
and interrupt reports at process completion. Counters, startup and explicit
reports, open-table refusals, the first ext4 latch, failed checks and hotplug
failures remain available without it. Private signal diagnostics have their
own fixture switch.

Debug builds and builds with `--native_exit_reports=y` emit `OK_NATIVE_IMAGE`
for Linux exec. Release evidence collectors that expect this marker need
the option, including the musl frame checks, native signal, child, pipe and
pthread validators, and journalled and ordered-data root probes. Ordinary
release exits still report new entry refusals and quarantined stacks.

Exit and explicit reports use the same network snapshot routine.
The network service gate keeps TCP and UDP wait accounting stable while
`net_stack` protects the copy of the transmit backlog counters and depth. Both locks are released before
printing. On ordinary exits `OK_NET_WAITS` reports a change in either
unqueued count and `OK_NET_TX` a change in refusals or drops. A full report
shows cumulative activity and also advances these baselines.

#### ObfuscationOS qualification

Set `--native_exit_reports=y` when configuring the kernel for the target
architecture and mode, then rebuild and export that SDK and relink the OS
image against it. This applies to release too. Startup records cannot
establish post-probe activity or reclamation. The names below omit `.py`.

| OS scripts in `scripts/` | Evidence |
| --- | --- |
| `test_clock_drift` | Fresh `OK_TIMER_LATENCY` after the busy phase and quit request |
| `test_linux_timers`, `test_cpu_sysfs`, `test_futex_smp_atomic`, `test_futex_lanes`, `test_smp_stress` | Timer, CPU, hotplug, wake and lock reports |
| `qemu_distro` | Native SMP runs on x86_64, aarch64 and rv64 require IRQ distribution |
| `test_native_udp_socket`, `test_display_input`, `test_module_files` | Multi-CPU send or kernel check evidence |
| `test_desktop_clipboard` | Debug kernel checks |
| `test_musl_userland` | `--require-runtime-frames`, also via `tools/qualify_workstation` with `--musl-runtime-frames` |
| `test_shared_files`, `observe_shared_write_seal_qemu` | Paired frame and shared-file ledger samples |
| `test_fork_race` | `OK_SMP_CPUS` shows user code on every online CPU |
| `test_audio_playback` | Sound interrupts and controller errors in the IRQ reports |

Also enable the option to collect exit-time lock evidence in
`test_halt_after_udp` and `test_durable_ext4`. These scripts tolerate
missing records. The kernel's own `scripts/qemu_test.py` checks hotplug
cycles when present.

The following OS runners in `tools/` require fresh frame or entry-stack
records, including those checked through shared validators.

| Evidence | Runners |
| --- | --- |
| Baseline, workload and recovery | `qualify_object_pressure`, `qualify_mips64_softfp`, `qualify_private_futex`, `qualify_native_threads` |
| PID 1 and adopted children | `qualify_native_init` (surviving PID 1), `qualify_native_pid1` and `qualify_service_graph` (terminal retirement) |
| Child lifecycle | `qualify_native_child_exit`, `qualify_native_child_exit_lineage`, `qualify_native_child_exit_pressure`, `qualify_native_child_wait`, `qualify_native_child_wait_smoke` |
| Credentials and threading | `qualify_native_credentials`, `qualify_native_pthread_smoke`, `qualify_native_robust_lists`, `qualify_native_futex_signal` |
| Pipes | `qualify_native_pipe_blocking`, `qualify_native_pipe_read`, `qualify_native_pipe_signal`, `qualify_native_pipe_sigpipe`, `qualify_native_pipe_vector`, `qualify_native_pipe_write` |
| Poll | `qualify_native_poll_mask_exec`, `qualify_native_poll_signal`, `qualify_native_poll_temporary_mask` |
| Signals | `qualify_native_directed_signals`, `qualify_native_process_signals`, `qualify_native_signal_delivery_x86_64`, `qualify_native_signal_masks`, `qualify_native_signal_production`, `qualify_native_signal_sleep`, `qualify_native_signal_wait` |

In `tools/`, `object_pressure_evidence` requires frame records in each
command interval. `native_init_adoption_evidence` checks PID 1's remaining
resources and at least four stack releases. `native_terminal_evidence`
checks retirement after the success marker. The shared decoders in
`object_pressure_evidence` and `entry_stack_evidence` and the final record
checks in `native_futex_events` also serve the individual probe validators.

The parser tests under `tests/tools/` use fixtures or replay captures.
For `audit_native_child_exit_pressure` enable the option when producing
the original serial capture. Replay itself and synthetic checks such as
`audit_native_signal_production` need no kernel build. Check this inventory
with `python3 -B scripts/test_exit_report_consumers.py --os-root OS_TREE`.

#### Report fields

Once the runtime armed its checks, the interrupt report prints on every
profile, with one CPU too:

```
OK_SMP_KERNEL scope=hardware debug=<0|1> online=<started CPUs> free_syscalls= bkl_syscalls= free_steps= free_concurrent= free_witnessed= max_free_parallel= bail_outs= bkl_acquired= bkl_contended= lock_violations= max_lock_depth= cpuK=<free>:<concurrent>:<witnessed>:<bkl acquired>:<bkl contended>:<bkl syscalls> ...
OK_SMP_KERNEL_FREE_SYSCALLS scope=hardware getpid= gettid= clock_gettime= clock_getres= read= write= pread64= pwrite64= lseek= fsync= fdatasync=
OK_SMP_KERNEL_FREE_FAMILIES scope=hardware identity= clock= file_io= fd= vfs= pipe= unix= tty= net= poll= futex= sleep= signal= timer= mm= cow_fault= process= wait= affinity= hotplug= other=
OK_SMP_KERNEL_BKL_FAMILIES scope=hardware <the same names>
OK_SMP_KERNEL_BAIL_FAMILIES scope=hardware <the same names>
OK_SMP_KERNEL_FREE_FAMILY_CPUS scope=hardware <the same names: on how many CPUs each ran free>
OK_SMP_KERNEL_CHECKS scope=hardware debug=<0|1> lock_violations= bkl_asserts= ... max_lock_depth=
```

A CPU is productive when it runs a free syscall, or holds the kernel lock in
a stretch marked as work, and is not SPINNING. A free syscall counts
`free_concurrent` when another CPU was productive at its start or end (and
neither spun), `free_witnessed` when another CPU finished a lock stretch or a
free syscall meanwhile, and `max_free_parallel` is 1 plus the productive
others at the highest sample. `free_steps` counts steps that served a thread
and never took the lock. The family lines count every dispatched syscall,
and every copy-on-write fault, as free, held or a bail-out (a call of an
unlocked row that a runtime check sent to the lock: a file provider without
concurrent I/O, a caller with sibling threads for an address-space change,
another thread's affinity). `bail_outs` is their total. A fresh I/O trap
normally runs free for a single-threaded caller with no outstanding call.
A free handler that needs serialized state before any side effect asks for
a locked retry (`smp::request_locked_retry`). Examples include background
terminal signals, another process's terminal association and a namespace
held by a mount.

Previously the step took the lock to classify a blocking pipe wait and
sent its pending frame through locked dispatch on every resume. The latter
counted as a bail-out even after a normal readiness wake. The owner now
parks, resumes and rearms from the retained description without the kernel
lock. This includes UNIX stream transfers and caught signals. Scalar
socketpair transfers and stream resumes count as `unix` even when the
description uses two pipe rings. Fresh vectored pipe and stream transfers
count as `fd`. Ordinary console write and writev run free for single-threaded
callers and count as `tty`. PTY wait resumes, other console operations and
process-wide signal actions can still take the lock.

Cancellation of a PTY, poll or child wait looks up the owner's entry-stack
lease and checks the published PID and TID before reading the indexed wait
object. A pipe wait is cancelled through its slot under the publication lock
([locking](locking.md)). Origin retirement checks the binding in the owner's
lease alone. Exec revokes only the leases saved from the old image before the
scheduler collapsed the group.

UDP and TCP calls, their waits, the network services and the link
poller hold the network service gate (`include/ok/net/service_gate.hpp`,
class B rank `net_service` 13) instead of the lock; bottom halves run
without it once userland started (`docs/qualification/SMP_SCALING_WP7A.md`).
Kernel diagnostic text is staged per CPU and written a whole line at a
time, so lines of free CPUs never interleave on the console. The
`smp_unlocked=n` build prints the same lines with nothing free. `OK_SMP_KERNEL_CHECKS` lists the assertion counters of
`docs/qualification/SMP_SCALING_WP0A.md`; check that each counter and `lock_violations` is zero in the guest. A non-zero count adds `OK_SMP_KERNEL_VIOLATION`
and `OK_SMP_KERNEL_ASSERT` lines naming the first violation and site per
CPU.

`scripts/test_kernel_work.py`, `scripts/test_ext4_gate_concurrency.py`,
`scripts/test_owed_wakes.py` and `scripts/test_linux_file_io_equivalence.py`
are hosted model tests. They cover the checks and evidence counters, the
gate, the owed-wake marks of the exact poll audit (`docs/modules/scheduler.md`)
and the free file path against the locked one. None of them runs a guest.

## Native threads on several CPUs

`src/user/runtime/smp.cpp` installs the shared capture's entry: it records
the CPU's entry, opens the user window and runs the thread on a copy of its
frame. The step reaches it without the kernel lock (WP6); only a caller that
holds the lock (the `smp_unlocked=n` arm, the hosted step models) has it
released for user mode and taken again, serving its interrupts while it
waits. Secondaries step only once the runtime admitted them, each through
`ok_smp_secondary_step` from `ok_smp_secondary_main`, and CPU 0's kernel loop
releases the lock around its userland step (`step_from_kernel_loop`). The
unlocked step on each admitted CPU can [retain the slot](scheduler.md#bounded-return)
for a bounded run of completed calls. Each user entry opens and closes its
own user window. Only the local CPU advances its generation and entry
count. It publishes the root before the odd generation, fences before
validation and closes with a release store. Nested kernel walks count
depth in the same CPU record. The [CPU time counters](procfs.md) change
mode at the boundaries of a backend invocation. The sequence protects
the transition timestamp and the one elapsed counter being charged.
On a secondary, returning from WFI or
taking a kernel interrupt ends idle before local timer or IPI work.
The guarded close on return from the backend also covers spurious wakes.

A CPU never retires a thread running elsewhere. Exec and exit_group claim
their group under its `task` lock and quiesce it: the claim freezes the
group, `quiesce_group` kicks the CPUs that still run a sibling and waits,
with the kernel lock and the signal gate released, until each sibling left
its CPU through `put_prev` (`docs/modules/scheduler.md`, group transitions).
A cross-process kill sets a pending exit that a thread of the target applies
at its next pick. Exec makes every step that can refuse it first (scheduler
`preflight_replace_image`, the entry stack plan, VFS retirement), so a
refused exec thaws the group and leaves siblings running.
Another CPU can still wake a frozen sibling. Exec collects TLS from the
live thread slots and takes one task-locked snapshot of state, ticket,
channel and completion for each pending VFS request.
`scripts/test_native_exec_eviction.py` and `scripts/test_group_transition.py`
run exec and exit with siblings on modelled CPUs through the actual runtime
(scope=model).

`step()` takes the next thread from its CPU's run queue or steals one
(`SchedulerState::pick`), on every profile and with one CPU too (the `(pid,
tid)` scan and its `legacy_select` option are deleted since WP6); threads are
queued by the transitions that make them runnable, and `put_prev` queues the
one leaving the CPU. A remote push interrupts an idle CPU or a CPU
in a user turn with a reschedule IPI. The queue owns the work even
if an interrupt is lost or arrives twice. A process stopped by job control is
never queued, stolen or marked, and an entry queued before the stop is
discarded when popped ([terminal contract](tty.md#93-stop-and-continue)).
The entry stack pool keeps one active
lease per CPU; the scheduler's no-argument current thread and activation act
for the calling CPU. Activation verifies the cached stack top against the
lease under the pool lock. Activation, deactivation, detachment, resumption
and immediate return check both inner canary edges (32 bytes each).
The return budget caches the expected words for the current lease.
Every trap rereads the stack bytes. RCU entry and resumption each use one
lookup of the local CPU record and retain the pass exchange with the coordinator.
The CPU pin holds the owner and lease across a sole caller's scalar
repeats. Each checks the active epoch, generation, top, capture address
and live bytes. Other operations renew the full owner check. Detachment
invalidates the view. Contiguous growth crosses an edge first. A discontinuous overwrite can escape detection until the
next full check, at latest on retirement before reuse. Test-point builds
check both 4 KiB pages at every transition. Inactive epoch lookups check the owner,
generation, state and quarantine under the pool lock. No hardware writer
owns the detached view. Preflight, lease top checks and retirement read
every word using the 256-byte period of the canary pattern. Preparation
expands one period across both guards. The origin and VFS continuation
records share one full inactive lease check under the kernel lock.
Independent preparation still checks its own lease.
The mapped supervisor canaries are separate from the user stack guard.
With more than one CPU started the interrupt report ends
with `OK_SMP_CPUS scope=hardware online=N cpuK=<user entries>:<local
ticks>:<IPIs received>:<IPIs sent>:<shootdowns waited for>`, where N and the
listed CPUs are the ones bring-up started.

## Futex user words

Futex user words are updated by atomic operations on the frame behind the
word (`src/user/futex_word.hpp`). `arch::execution::user_word` resolves an
aligned user address to its kernel pointer; a write first gets a private
writable copy-on-write frame, as a user store would. Word operations use
sequentially consistent atomics. FUTEX_WAKE_OP updates the second word with
one read-modify-write. A WAIT can reject a mismatch before taking a frame
pin or allocating a record. A match requires a fresh load under the bucket
before enqueue. CMP_REQUEUE compares with one load. Robust-list retirement
loads and compare-exchanges the owner word,
and `clear_child_tid` is one store. Futex waits queue on 64 hash buckets
with their own locks (`futex_bucket`, smp-scaling WP4c): FUTEX_WAIT compares
the word and queues under its bucket (through `uaccess::with_user_word`), and
WAKE_OP and CMP_REQUEUE hold the caller's `mm` and both buckets, so a compare
and the enqueue or requeue that follows it cannot be split by another futex
call. If READY or TIMEOUT wins before initial origin binding, the exact
ticket still authorizes the result. Only a pending ticket can restart.
Signal selection uses the immutable request and deadline. The arm trace
uses the original key, so neither reader copies links, keys or frame pins
that a concurrent requeue can change under the bucket locks.
Requeue prepares destination pins before waking anyone, counts successful
wakes and moves under each waiter's task lock, and fills positions lost to
expiry in queue order.

UP i386 uses plain aligned accesses. The SMP build targets i686 with
CMPXCHG and CMPXCHG8B. The build refuses the plain fallback when
`OK_ARCH_SMP_START` is defined. The SDK profiles
`kernel-lock-atomic-word-...-v2` (wake-op) and
`kernel-lock-atomic-compare-...-v2` (requeue) export `smp_atomic = 1`: atomic
with respect to every CPU that can run user code on the profile.
`scripts/test_futex_word.py` races the primitives against host threads
(scope=model).

## CPU hotplug

`smp::stop_secondary_cpu(kernel, cpu)` and `smp::restart_secondary_cpu(kernel,
cpu)` take a started secondary CPU offline and back. UP builds return
`unsupported`. CPU 0 never leaves and runs both
calls; one request runs at a time (the `hotplug_turn` try-only token). Since
smp-scaling WP7b the calls take no kernel lock; a caller that holds it (the
`smp_hotplug_test` knob, the boot check) has it released while the call
waits (rule W0).

[Kernel RCU](rcu.md) tracks a separate participant set. At boot and restart
the requester publishes `starting` and calls the architecture start routine.
Success publishes `admitted`. Every start error uses the same cancellation
as a timeout, moving an unclaimed record to `offline`. Only an admitted
secondary can claim `joining`. It then sets up local delivery, checks both IDs and
joins RCU before changing the record to `online`. Only that acknowledgement
allows the requester to publish its online bit or admit it to the scheduler.
An identity or join failure leaves the CPU halted and outside the mask.
A timeout in `joining` cancels the acknowledgement. If the join succeeds
late, the target retires its own membership before parking. User
and idle intervals publish ordered quiescent states. Serving waits and long
kernel loops have lock-free checkpoints. A stop timeout cannot remove an
RCU participant.

Stop first removes the CPU from the scheduler's online set
(`SchedulerState::offline_cpu`: a process whose mask has no other online CPU
makes it fail with `EBUSY`; the queue is closed and its threads move under
their `task` locks). Only after successful removal does it mark the CPU
`stopping`, post return work and send the park kick. If the CPU consumes
the kick while acquiring the kernel lock, the post still vetoes idle.
At its next loop pass, outside user code and holding nothing, the CPU:

- clears its runtime per-CPU state (`ok_smp_cpu_leaving`, which touches only
  its own slot and records);
- leaves the online mask, so IPIs and shootdowns stop covering it and every
  routable controller refuses it as a target;
- moves its device lines away under the router lock
  (`retarget_platform_irqs_away`);
- serves what its controller already accepted, stops its local timer and
  clears `ipi_pending`;
- reports its final RCU pass at zero depth and retires its membership;
- parks: x86 halts with interrupts masked (`cli; hlt`) until INIT. Arm
  turns its GIC CPU interface off and calls PSCI CPU_OFF, which the requester
  confirms with AFFINITY_INFO. RISC-V returns to the `boot.S` park loop through
  `ok_riscv_hart_park`, which clears its mailbox entry.

If RCU refuses the final departure the target publishes `halted` and traps
with its obligation intact. It cannot be restarted as an offline CPU.
The requester waits up to 2 s for the park. On a timeout it marks the
topology entry halted, so `Kernel::tick` does not schedule on that CPU.
A halted x86 CPU still uses its GDT, TSS and IST stacks for exceptions.
The requester sends INIT and waits for reset before rebuilding them for SIPI.
Restart reuses the CPU's stack and the architecture's start path (x86 repeats
INIT-SIPI and the TSC handshake, printing no second `OK_TSC_SYNC` line, and
fails with the CPU parked when the handshake does not verify), waits
for it to come online with its reported id, puts it back in the online mask,
checks IPI delivery and calls `scheduler.online_cpu`. A missing IPI answer
reports an error while the admitted CPU stays online. Device lines are
not rebalanced onto it. Nothing a parked CPU could touch is freed, and
`OK_SMP_CPUS`, `OK_SMP_IRQS` and `OK_SMP_KERNEL` keep listing it with its
cumulative counters.

Requests come from:

- userland, through `/sys/devices/system/cpu/cpuN/online`
  ([sysfs](sysfs.md)). The write files a request without the kernel lock and
  waits for CPU 0's service pass; `sched_setaffinity`, `sched_getaffinity`
  and `getcpu` complete the interface;
- the debug boot test point, which stops CPU 1, raises an IPI at it while
  parked (which must not be taken), restarts it and requires an IPI answer:
  `OK_SMP_HOTPLUG_BOOT scope=hardware cpu=1 stop=<pass|fail>
  parked_ipi=<pass|fail> restart=<pass|fail> ipi=<pass|fail>`;
- the debug-only option `smp_hotplug_test`, which makes CPU 0 cycle the
  highest started secondary every 100 ms while native userland runs. Every
  interrupt report then repeats a cumulative `OK_SMP_HOTPLUG scope=hardware
  cycles=<n> failures=<n> cpu=<id>`; the last one is the verdict.

## What stays serialized

The step and most syscalls run without the kernel lock
([locking](locking.md) lists what still takes it). What remains serialized:

- **Under the kernel lock:**
  - Publication and group transitions for fork, clone, vfork, execve, exit, exit_group,
    wait4, waitid, child_events and the [process job calls](process-jobs.md).
  - setpgid, setsid, the credential setters, getresuid and getresgid;
  - `clock_settime`;
  - module, mount, reboot and power calls;
  - Linux System V IPC, POSIX message queue calls, route netlink transfers,
    memory locking and scheduling policy calls.
  - Calls refused by the unlocked route. The checks depend on the
    operation, sibling threads, object, signal mask and continuation.
    See [the dispatch exceptions](locking.md#what-still-takes-the-big-kernel-lock).
- **Under one global gate or lock:**
  - all signal state, under the signal gate. Free signal calls of different
    processes therefore run one at a time, though in parallel with
    everything else;
  - network device service, waiter publication and socket lifetime under exclusive network admission;
  - the descriptions table, terminals, task table and thread deadlines, each under one class A lock. Untimed waits skip deadline removal.
    Channel and timeout completions batch kicks by destination CPU.
  - page ownership and promise refills, under the native page pool and
    frame locks. [Local credits](memory.md) cover repeated small exchanges.
- **Per object:**
  - each filesystem runs one operation at a time (its provider gate);
  - each description serializes its own offset-dependent I/O;
  - each process's address-space changes take its `mm`;
  - local timer calls take a process row and use partitioned deadline queues;
  - independent UDP receivers and TCP pairs can copy in parallel. See
    [the lock order and process transactions](locking.md#process-transactions).
- **Other limits:**
  - a driver waiting for its device keeps whatever its caller holds while it
    halts;
  - the global tick, `ok_interrupt_tick()` and the timer latency histogram
    stay on CPU 0;
  - UP builds take the same locks uncontended (`UpLock`).

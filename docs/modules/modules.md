# Kernel Modules

`ok::ModuleManager` owns the kernel module graph. See the [native loader](native-module-loader.md) for relocatable objects
and [module files](module-files.md) for the lifetime of open devices.

## Manifest Contract

Each module exposes a `ModuleManifest` with:

- `name`, `version`, and `module_class`;
- dependency, exported-service, and required-service lists;
- `ModuleExecution`, either `inline_core` or `kernel_process`;
- `ModuleThreading`, either `single_threaded` or `per_cpu`;
- `abi_version`, currently `kernel_module_abi_version == 111`;
- a capability mask declaring service export/use, kernel-process ownership,
  per-CPU workers, user ABI, driver ABI, or GUI behavior;
- `ModuleRestartPolicy`;
- `ModuleResourceBudget` for maximum threads, services, memory pages, and
  handles.

The current contract is module ABI 111 with public UAPI 0.25.0 and SDK manifest
schema 1. The exporter writes the same generation into every SDK manifest, and
the OS consumer must check the generation before linking. Rebuild native
extensions against the exact architecture/mode/compiler SDK; older generations
cannot be reused. The native C++ ABI generation, the public user-space UAPI
version and the manifest schema are three separate contracts. The generation
history is recorded at the end of this document.

The [process jobs](process-jobs.md) contract includes
`native_process_jobs_profile` to the SDK manifest and
`ok/user/native_process_jobs_profile.hpp` to the SDK. The exporter checks
64 jobs, depth one, eight deliveries per pass and 1,024 process slots
against the scheduler headers. The OS consumer must validate this profile
separately from POSIX job control.

The manager rejects unsupported ABI versions, duplicate module names, dependency
cycles, missing required dependencies, missing required services, duplicate
service publication, capability mismatches, and resource budgets that cannot
cover the requested execution/threading model.

## Device completion and IRQ polling

The import table includes
three functions in `ok::interrupt` from `ok/interrupt/platform.hpp`.

- `signal_event(EventSequence&)` advances a sequence and kicks every
  registered remote CPU. Publish the completion first. Signals may coalesce.
- `wait_for_event(EventSequence&, usize expected, u64 deadline, IrqLine line = max_irq_lines)`
  makes one wait attempt. The deadline is absolute monotonic time in ns.
  All ones means no deadline. A line restricts remote notifications for new
  and republished IRQ work. The default accepts any line. Sequence signals
  always reach registered waiters.
- `poll_device_irq(DeviceBinding&, IrqPoll)` requests bounded queue service
  from the binding's own bottom half.

Use a bound line or the default for any wait that depends on device
service. On x86_64 with the 8259 fallback, only CPU 0 receives device
interrupts. Secondary device waits return false even with a deadline.
Serve local interrupts and poll the device there. For a purely software
condition that can progress independently of IRQ drains, pass
`software_event` as the last argument. This skips line subscription and
allows a secondary to sleep until a software signal, deadline or other
wake on either PC route.

Keep the event and binding alive until users and callbacks have stopped.
Sample `EventSequence::observe()` **before** testing readiness. Use the
device's normal locking or release/acquire protocol for data and ownership.
Do not reset the sequence or let the counter wrap back to its sampled value
between sample and admission. A true wait result means recheck, including
on expiry and unrelated interrupts. A false result requires polling, for
example before IRQ startup, after retirement or without a usable clock.
Wait in a sleepable context with no spin lock, RCU reader or lock needed by
the producer. A wait retains the caller's kernel lock.

For example, let `q.progress` be an `EventSequence`. After publishing
a completion the handler calls `signal_event(q.progress)`. The submitter
can use this loop with `ok` and `ok::interrupt` in scope.

```cpp
for (;;)
{
    const auto expected = q.progress.observe();
    if (q.consume_ready())
    {
        return true;
    }
    const auto now = arch::monotonic_nanoseconds();
    if (!now || now.value() >= deadline)
    {
        return q.final_probe();
    }
    if (wait_for_event(q.progress, expected, deadline, q.irq.line()))
    {
        drain_platform_irqs();
    }
    else
    {
        smp::serve_while_polling();
        q.poll_hardware();
    }
}
```

For a request completed by the bound handler, construct
`DeviceCompletion` before the first device check. Its `wait(deadline)`
uses the kernel's per-line sequence, drains handlers and samples again
before the caller's next check. The existing `wait()` keeps a bounded
retry. Always check the request itself, including on shared lines.

For module wait queues and completions outside a kernel task, CPU 0
also drives scheduler deadlines while the native runtime is active.
An earlier scheduler timer can end a sleep attempt. Keep the original
request deadline across rechecks. The [module wait rules](module-services.md)
describe how these waits run ready tasks and service timers.

For moderation, acknowledge device causes and call
`poll_device_irq(irq, {notify, one, pending, 64, 200'000})` on every
invocation, including a deferred pass with no fresh cause. All three
callbacks receive the bound device pointer. `notify(void*, bool)`
disables or enables this queue's notifications and completes the required
device writes. `one(void*)` consumes at most one record and returns false
on empty. `pending(void*)` checks for work without consuming it. The
driver supplies DMA synchronization, MMIO ordering and bounded callbacks.
Both budgets must be positive. Defaults are 64 records and 200 µs,
capped at 256 records and 1 ms. The first bounded `one` attempt runs even
if disabling notifications already took the time budget. The kernel
checks elapsed time between records. Allow for a callback in progress
and the final pending and rearm checks when choosing the budget.

A busy queue stays suppressed and runs on a subsequent drain. On empty,
the kernel enables notifications, fences and checks again. A racing
record suppresses notifications again and schedules another pass. Other
sharers can still interrupt. Between pending batches the kernel gives
the local controller a bounded opportunity to deliver fresh interrupts.
Republishing a retry wakes line and any-line waiters without moving the
line. The kernel retains no poll callback pointers.
Handle errors with the driver's normal fallback and quiesce before removal.

The new `EventSequence` holds an atomic machine word and an atomic CPU
mask. `IrqPoll` holds the three callbacks, record budget and ns limit.
`DeviceBinding` gains a sequence pointer, affecting derived `DeviceIrq`
objects. `DeviceCompletion` gains the expected machine word.
`IrqRouter::Line` gains a deferred-sharer mask. The router adds
`polling_here`, `defer` and drain overloads for completion and retry
publication. The `software_event` selector is an inline constant. It adds
no import or storage to a binding. The inline `sched::IdleWindow::cancelled`
query uses existing state. Task and wait queue layouts are unchanged.

## Lifecycle

`start_all()` sorts modules by dependency and then by init priority. A module
moves through `probe`, `init`, `start`, and service publication. Shutdown and
stop walk the started list in reverse order so dependents are stopped before
their providers.

Modules can publish services through `ServiceRegistry`. Callers query services
by stable string IDs such as `gui.compositor` and `gui.desktop`.

## Kernel-Process Modules

Modules with `ModuleExecution::kernel_process` are registered as
scheduler-visible background processes named `mod:<module-name>`. The GUI
module uses this path as `mod:kernel-gui`.

`ModuleManager::bind_kernel_process()` connects the manager to the scheduler and
architecture operations. Per-CPU modules request worker threads through their
manifest and must provide a resource budget large enough for the active CPU
count. Restarting a kernel-process module reuses its scheduler process record.

The debug shell can kill supervised `mod:*` records only from the `kernel`
debug user. The module supervisor recreates eligible records and logs the
restart to the console and `/tmp/kernel.log`.

## Image Metadata

`ModuleImageLoader` parses two metadata formats:

- `OKMOD`, a text metadata format used for configuration packages;
- Linux ELF `.ko` metadata, including `.modinfo`, exported/imported symbols,
  relocation counts, init/exit section presence, signatures, and architecture.

`ModuleSymbolRegistry` stores exported kernel symbols and resolves module
imports. Linux driver requirement baselines, symbol coverage tracking and structure
layout snapshots belong to the OS compatibility layer, not this kernel module
mechanism.

The parser does not apply relocations or verify signatures.
`Kernel::load_external_kernel_module` in `src/core/kernel.cpp` checks for
ELF first. It calls `NativeModuleLoader::load_file` for a native ET_REL
object with an `.ok_module` descriptor. Linux .ko files without that
descriptor are unsupported. Other files go to `ModuleImageLoader`.
The optional [liblinux domain](liblinux.md) admits its own restricted
`ET_DYN` fixtures by hash at boot and on each network restart. It does not
execute Linux `.ko` files.

An optional distribution `KernelExtension` may accept an OKMOD configuration
package and activate a component already statically linked into the image. The
kernel has no desktop package names or concrete external module types. The OS
owns package lookup policy, implementations and integration tests, consuming only
exported SDK artifacts. The optional C factory `ok_boot_extension` selects that
in-process extension; the C++ callback interface requires the same SDK/toolchain.

`OK_MODULE_METADATA` reports metadata and lifecycle model coverage. In particular,
relocation records are not applied relocations, signature strings are not verified
signatures, and metadata parsing does not establish compatibility with a Linux
kernel release.

## Canonical metadata ownership

The bounded [metadata-buffer owner](metadata-buffers.md) retains one exclusive
block session, immutable canonical blocks, read pins and discardable private
transaction versions. It does not publish journal commits or home writeback.

## Test Coverage

Roadmap tests cover:

- single-module lifecycle and reverse stop order;
- missing dependencies, missing services, duplicate services, and dependency
  cycles;
- ABI-version and capability enforcement;
- restart-policy behavior and restart counters;
- OKMOD and Linux `.ko` metadata parsing;
- native symbol import resolution;
- kernel-process module creation, per-CPU workers, and process reuse after
  restart;
- the built-in module graph used by the kernel debug suite.

## Executable native modules

Built-in modules above are linked into the image. Executable modules (ELF
relocatable objects placed, relocated and initialized at run time, with
dependency counts and unload refusal) are `ok::NativeModuleLoader`; see
`native-module-loader.md`.

## SDK consumers

[Block I/O](../qualification/ASTRA_4_BLOCKIO.md) affects the
`BlockDevice` and `Node` virtual tables, block sessions and provider
layouts. The [window service](window-service.md) uses version 3 and
56-byte events. Rebuild both providers and consumers with the matching SDK.

## ABI history

The entries below describe changes at each generation. Version checks
and capacity values in older entries belong to that generation.

ABI 111 changes [user address bounds](../design/LOW_USER_ADDRESSES.md)
on i386, aarch64 and rv64. The i386 kernel and its modules use the high
direct map. Obtain physical DMA addresses from the module memory service
or the architecture helpers. Rebuild modules for the matching SDK.
Public UAPI stays at 0.25.0.

ABI 110 changes no exported layout or virtual function. The x86_64 kernel and
its modules now lie [in the top 2 GiB](../design/LOW_USER_ADDRESSES.md), so an
x86_64 module must be compiled with `-mcmodel=kernel` (part of the SDK's
`cxxflags`): older modules can hold unsigned 32-bit references that no longer
reach the kernel. There, a kernel pointer is no longer a physical address
either. Drivers take bus addresses from `native_module_physical_address`, the
DMA calls or `ok/arch/direct.hpp`, and reach the PCI placement windows at
`pc_device_offset`.

ABI 109 adds [event queues](event-queue.md): `/dev/events` and
`ok/uapi/event_queue.h`. `OpenFileDescription`, `ProcessResources`, the epoll
table (32 instances) and the lock ranks change layout, and the module file
table reserves misc 10:245 and the name `events`. UAPI 0.25.0 adds that header,
`OK_E2BIG`, `OK_EPROTO`, `OK_ENETDOWN`, `OK_EHOSTUNREACH` and `OK_ECANCELED`.

ABI 108 adds tagged block queues (`driver::BlockQueue`, `block::Batch`), PCI
functions claimed by a module with their BARs, DMA memory and MSI-X lines
(`driver/pci.hpp`), interrupt waits against an event sequence with bounded
polling, IPv6 address and route state in `InterfaceConfig`, FAT and ISO media,
batched page faults, reservation credits per processor and optional compressed
memory. The IRQ router, `Kernel`, `FrameAllocator`, `MemoryManager`,
`SchedulerState`, `ProcessResources`, `IdleWindow`, `FilePageCache`,
`Ext4FileSystem`, the socket services and the process information types change
layout. Storage drivers sample the line before they probe readiness.
`net::NativeUdpTransmitState` gains `carrier`, true by default. The public
UAPI stays 0.24.0.

The joined headers also cover [System V IPC](sysv-ipc.md), [message
queues](mqueue.md), route netlink, [process jobs](process-jobs.md),
time-sharing attributes and memory locks. Check the lock table for
`sysv` and `mqueue`. Linux call paths include pidfds, clone3, splice,
queued signals and the scheduler queries. `Node::allocate_range` affects
derived file providers.

ABI 107 adds inotify, promised memory, address spaces lent to a vfork child,
growing TCP windows, epoll ready lists and kernel entry stacks of constant
cost. `Kernel`, `FrameAllocator`, `MemoryManager`, `SchedulerState`,
`ThreadControlBlock`, `ProcessResources`, `OpenFileDescription`,
`EpollObject`, the entry stack pool, `FilePageCache`, `Ext4Node`,
`Ext4FileSystem`, `tcp::EndpointTable` and its buffers, `NativeUdpService`,
`IdleWindow` and the lock ranks change layout; file system nodes gain
`read_chunk`. UAPI 0.24.0 adds `OK_MAP_POPULATE`.

ABI 106 adds named pipes, paths of up to 4096 bytes, vectored and synchronous
file calls and shared mappings of files in RAM. Saved paths live in
`core/path.hpp` and refer to a page pool. `VirtualFileSystem`, `ProcFileSystem`, `DeviceFileSystem`,
`FileDescriptorTable`, `ProcessResources`, `DesktopObjects`, `SchedulerState`
and the shared file and native stat request types change layout. The public UAPI
stays 0.23.0.

ABI 105 raises `max_process_fds`, `posix::max_open_files` and
`max_epoll_entries` from 64 to 1024 and `max_memory_areas` from 128 to 4096.
`MemoryMap` keeps 24 areas in place and the others in pages; it moves and no
longer copies, so take a copy with `clone_from`. A `ThreadControlBlock` carries
the thread's name. `FileDescriptorTable`, `ProcessResources`, `EpollObject`,
`ThreadControlBlock` and `SchedulerState` change layout. The public UAPI stays
0.23.0.

ABI 104 raises `max_threads_per_process` from 8 to 32. A process block holds the
first eight TCBs; `ProcessControlBlock::thread_slot` reaches the banks that come
with the ninth, seventeenth and twenty-fifth thread, so a TCB array is no longer
contiguous. `max_user_threads` (8192, one per entry stack) bounds the per-thread
object pools. `max_process_pipes`, `max_unix_endpoints` and
`unix_pathname_endpoint_capacity` grow from 128 to 512 and a pipe's first page
leaves the static table. Processes carry supplementary groups, which
`fs::Credentials` refers to. `native_job_control_waitid_profiles` (10) replaces
`native_job_control_waitid_rv32_only`. The public UAPI stays 0.23.0.

### Playback in ABI103

The [audio service](audio.md) adds `ModuleDeviceClass::audio`, the
`ok.audio.playback.v1` driver interface, an interrupt event source and
the independently versioned `ok/uapi/audio.h`. The exporter checks the
device class, interface name, completion records and flags, request values
and C records. Each SDK
includes the headers, their hashes and `native_audio_profile` in its
manifest. Presence of the profile says nothing about attached hardware.

The
[integration checklist](../qualification/AUDIO_PLAYBACK.md) lists the
matching declarations and consumer checks.

### Window service changes in ABI103

- `ok/display/device.hpp` adds protected nonvirtual `InputDevice::report_loss()`
  and a private flag. Drivers publish `ok.input.device.v2` and fill
  `std::span<InputSample>` in `poll` so each record carries its wake origin.
- `ok/display/seat.hpp` changes the seat layout and the kernel's
  `InputTaker` callbacks for device loss, retirement masks and actual blanking.
  `finish_input()` collects wakes after a handover. `Seat::retire` reports
  scanout and input errors separately.
  `revocation_pending(pid, display)` replaces `revoked()` and
  `retirement_pending()` replaces `blank_pending()` and includes any
  mapping revocation the input taker still has to finish.
- `ok/window/service.hpp` changes the service and desktop state and splits
  scene capture from copy completion. Each serial tracks delivery, completion
  and black substitutes.

### Earlier generations

ABI103 combines playback, typed IRQ and shutdown interfaces, the window service and the changes to waits, shared memory,
file calls, the name cache, program start and RCU. The layouts of
`PageMapping`, `ThreadControlBlock`, `ProcessControlBlock`, `OpenFileDescription`,
`SchedulerState` and `Kernel` change. The same generation covers the
ext4 checkpoint state and durable report, plus the lock ranks for
mapped files, providers and console writes.
UAPI 0.23.0 adds `OK_SYS_CHILD_EVENTS`
(1036, version 1) alongside the window requests through `GET_TITLE`.
The TCP profile has 192 streams, 160 connections, 32 listeners, a
backlog of 64 and 16 KiB each for send and receive. The manifest schema
stays at 1.

ABI102 (`feat/window-compositor`) gives the compositor its scene
(`window-service.md`) against ABI101. Public UAPI 0.22.0.

- `ok/uapi/window.h`: `GET_SCENE`, `FRAME_DONE`, `GET_TITLE` and their records;
  the events `FRAME`, `SCENE` and `LOCKED`; `ok_window_set` gains the pointer's
  shape and three reserved words before the title.
- `ok/core/module_files.hpp`: `ModuleMapping::read_only`, false when a module
  leaves it out.
- `ok/display/seat.hpp` updates `InputTaker` and the seat layout. Input ownership
  is queried at delivery. The seat reports lease loss, present progress and
  successful blanking to the window service.

That release required ABI102 and UAPI 0.22.0. Its validators and contract
tests rejected ABI84 through ABI101 and ABI103.

ABI101 (`feat/window-input`) gives the window service the seat's input
(`window-service.md`) against ABI100. Public UAPI 0.21.0.

- `ok/uapi/window.h`: the compositor's role, `ACT`, `SET_SCREEN`, `LOCK`,
  `UNLOCK`, `SET_CLIPBOARD`, `GET_CLIPBOARD`, their records and the events for
  the focus, keys, buttons, the pointer, the wheel and the clipboard. The
  reserved words of `ok_window_event` carry the modifiers and the time.
- `ok/display/seat.hpp`: `InputTaker`; the layout of `Seat` changes.

The markers, validators and contract tests move to 101 and refuse 84 to 100 and
102. The OS requires 101 and 0.21.0.

ABI100 (`fix/linux-write-and-net`) gives a process limits for its stack and open
files besides memory, and a main stack that grows (`process-resources.md`):
`ProcessResources` holds `limits` in place of `memory_limits`, and the stack's
bounds. `PosixService` writes and reads a file request whole
(`file_position_lock`, `write_held`). Each execution backend gained
`update_space`, which changes a live address space in place
(`NATIVE_EXECUTION.md`). `native_module_user_range` now brings pages in, so a
module must hold no spin lock across it (`module-files.md`). Public UAPI stays
0.20.0.

Later in the same generation (`fix/stale-wait-prune`): `SchedulerState` gains
the non-virtual `observe_wait`, without a layout change of its own.

The markers, validators and contract tests moved to 100 and refuse 84 to 99 and
101. The OS required 100 and 0.20.0.

Since then the branches for waits, shared memory, split file calls and RCU
changed exported layouts, among them `PageMapping`, `ThreadControlBlock`,
`ProcessControlBlock`, `OpenFileDescription`, `SchedulerState` and `Kernel`. A
module built against the released ABI100 SDK does not fit this kernel. Rebuild
it against the combined ABI103 SDK.

ABI99 (`feat/native-windows`) adds the window service (`window-service.md`)
against ABI98. Public UAPI 0.20.0.

- `ok/uapi/window.h` is new: the records and requests of `/dev/windows`.
- `ok/fs/module_file_table.hpp`: the table has a slot and 256 files for the
  kernel (`kernel_file_slot`, `kernel_file_capacity`), so `ModuleFileTable`
  grows; modules keep their 128 files (`module_file_capacity`).
- `ok/memory/module_memory.hpp`: `ModuleMemory` has accounts for the kernel
  (`kernel_memory_slot`) and grows, and `NativeModuleLoader` with it.
- `ok/smp/lock.hpp`: `LockRank::window` (41).

The markers, validators and contract tests move to 99 and 0.20.0 and refuse
84 to 98 and 100, 0.19 and 0.21. The OS requires 99 and 0.20.0.

ABI98 (`fix/ds-followups-2`, paired with the OS branch of the same name) raises
the UNIX listen backlog (`max_unix_backlog`) from 4 to 16 against ABI97:
`UnixEndpoint` and with it `SchedulerState` grow, and an endpoint gained
`full_listener`. The SDK's `unix_pathname_backlog_capacity` says 16. A blocking
`connect` and `accept` now wait (`abi/linux-unix-pathname.md`). Public UAPI
stays 0.19.0.

ABI98 also adds a second PCI driver window on i386 and x86_64
(`pci_driver_spare_window`, `pci_driver_slot(slot, spare)` in
`ok/arch/pci_window.hpp`), without a layout change.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 98, refuse 84 to
97 and 99, and keep refusing the older values they listed. The OS requires 98
and 0.19.0.

ABI97 (`feat/ds-abs-input`, absolute pointers for the desktop session, paired
with OS `feat/ds-input`) changes exported declarations against ABI96
(`git diff 566fd4c.. -- include/`). Public UAPI 0.19.0.

- `ok/display/device.hpp`: the new `display::InputAxis` and the virtual
  `InputDevice::axis(u16)`, appended after `deactivate` with a default that
  refuses, so the vtable grows and drivers without absolute axes need no
  change. `display::Seat` gains `input_axis`.
- `ok/uapi/input.h`: `struct ok_input_axis_info` (32 bytes) and
  `OK_INPUT_IOC_GET_AXIS`; every older record, request number and
  `OK_INPUT_UAPI_VERSION` stay. `OK_UAPI_VERSION_MINOR` is 19.

ABI97 also carries the RAM namespace's capacity (`fix/ds-base`, paired with OS
`feat/ds-base`), against ABI96: in `ok/fs/vfs.hpp` `max_ram_nodes` grows
from 128 to 512 and `max_ram_file_buffers` from 32 to 48,
`max_ram_link_entries` and `ram_runtime_reserve` are new, `RamNode` replaces
its 64-entry child array with an embedded list record (so `RamNode`,
`VirtualFileSystem` and `Kernel` change layout) and gains
`filesystem_statistics`. Behaviour visible to native and Linux code: an
exhausted RAM filesystem or full RAM directory reports ENOSPC instead of
ENOMEM, and `statfs` works on RAM nodes (`filesystem.md`). No UAPI header
changes for it.

ABI97 also raises `max_process_fds`, `posix::max_open_files` and
`max_epoll_entries` from 32 to 64 (`feat/ds-abs-input`): libwayland duplicates
the descriptor of every event source, so a compositor with eight input devices
ran out before its first client could pass a buffer. `Process`, `Thread`,
`EpollObject` and the native `SelectSets` (64-bit masks) change layout.

ABI97 also raises the system-wide tables behind descriptors:
`max_process_pipes` from 16 to 128, `max_unix_endpoints` and
`unix_pathname_endpoint_capacity` from 32 to 128, and `max_open_descriptions`
from 256 to 512. A desktop session ran out of stream buffers, and the lock
screen could no longer reach sessiond. `system_process_pipes`,
`system_unix_endpoints` and `system_open_descriptions` are the slots only
system accounts (`user::is_system_uid`) may claim
(`abi/linux-unix-pathname.md`). `SchedulerState` changes layout.

ABI97 also raises `max_timerfd_objects` from 16 to 64 (`fix/ds-followups`): a
Wayland client keeps one for key repeat, so the seventeenth window failed. The
same branch changes the layout of `RunQueue`, `ThreadControlBlock` (the time
fair queues), `Ext4FileSystem` and `SharedMemoryFiles`.

ABI97 also adds the clock of the PC and Malta profiles, without a layout
change: `EpochSource::mc146818`, `read_mc146818` in `ok/time/rtc.hpp`,
`AcpiCmosClock` and `parse_acpi_cmos_clock` in `ok/boot/acpi.hpp`, and
`CmosClock`, `discover_realtime_source` and `install_cmos_clock` in
`ok/arch/realtime.hpp` (`../qualification/QUALIFIED_REALTIME.md`).
`CLOCK_REALTIME` answers on i386, x86_64, mips and mips64 from boot, where it
failed or started from the root's last write.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 97, refuse 84 to
96 and 98, and keep refusing the older values they listed; the UAPI checks
refuse 0.18 and 0.20. The OS requires 97 and 0.19.0.

ABI96 (`feat/gpu-k2-mmap`, GPU plan stage K2 row 15 and the module file
small items, paired with OS `feat/gpu-k2-gate`) changes exported declarations
against ABI95 (`git diff 91e4b58.. -- include/`, main with `feat/gpu-k2`).
UAPI stays 0.18.0: no UAPI header changes (positioned and vector I/O and
`lseek` reuse the existing syscall numbers).

- Driver-backed user mappings (`module-files.md` row 15):
  `ok/core/module_files.hpp` defines `OK_MODULE_FILE_MAPPINGS`, the ABI types
  `ModuleMapRequest`, `ModuleMapping` and `ModuleFault`, appends the virtuals
  `mmap`, `fault`, `map_open` and `map_close` to `ModuleFileOperations` (its
  vtable grows) and exports `native_module_unmap_mapping_range` (18 module
  file exports); it now includes `ok/memory/frames.hpp` and
  `ok/memory/kernel_mappings.hpp`. `arch::execution::PageMapping` gains
  `attribute` (same size), and the backends gain `insert_device_page`,
  `clear_device_pages`, `device_page_attribute` and `DevicePageCache`. New
  kernel header `ok/user/module_mappings.hpp` (`ModuleMappingTable`);
  `smp::LockRank` gains `module_maps` (44).
- Positioned and vector I/O, `lseek` and `fstat` on module files:
  `posix::FileStatusProvider` gains `anonymous_inode`, `fs` gains
  `anonymous_module_file_inode`, and the Linux stat codec reports anonymous
  module files as Linux reports `anon_inode` files.
- Signals interrupting module waits (`module-files.md` "Signals", branch
  `feat/gpu-k2-signals`, still ABI96: no layout, vtable or export changes):
  `ok/core/module_files.hpp` defines `OK_MODULE_FILE_SIGNALS` and
  `module_restart_syscall` (-512, Linux `-ERESTARTSYS`);
  `sched::TaskPlatform` requires `interrupted()` and
  `ok/sched/kernel_task_loop.hpp` declares `sched::module_call_interrupted`;
  the restart adapter's `Family` gains `module_call`
  (`ok/user/native_syscall_restart.hpp`).
- Seat node access and RAM filesystem ownership (`display-input.md` "Who may
  open the nodes", branch `feat/ds-services`, still ABI96: no layout or export
  changes): `DeviceFileSystem::SeatDevice` overrides `change_mode` and
  `change_owner`, `RamNode` overrides `change_owner`; both fill existing
  `Node` vtable slots.

The branch was developed over ABI95 and restacked onto 96 after `feat/gpu-k2`
merged. Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 96, refuse 84 to
95 and 97, and keep refusing the older values they listed; the UAPI checks
still refuse 0.17 and 0.19. The OS requires 96 and 0.18.0.

ABI95 (`feat/gpu-k2`, GPU plan stage K2 rows 12, 13, 14 and 16 and decision
6, paired with OS `feat/gpu-k2`) changes exported declarations against ABI94
(`git diff 837806e.. -- include/`, feat/gpu-k1). Public UAPI 0.18.0 with
display UAPI version 2.

- Module files (`module-files.md`). New `ok/core/module_files.hpp`: 17 new
  kernel exports, `native_module_register_chrdev` through
  `native_module_sysfs_device`; the ABI types `ModuleFile`, `ModuleCall`,
  `ModuleCallFlags`, `ModuleFileOperations` (virtual), `ModuleCharRegion`
  (opaque), `ModuleBus`, `ModuleSysfsDevice`. `ok/core/module_services.hpp`
  includes it.
- New kernel headers `ok/fs/module_file_table.hpp` (`ModuleFileTable`,
  `kernel_module_files`, `bind_module_files`), `ok/fs/module_device.hpp`
  (`ModuleDevice`) and `ok/sched/module_file_handle.hpp`
  (`ModuleFileHandle`). `fs::Node` gains the virtual `module_device()`, so
  every node's vtable grows. `sched::OpenFileDescription` gains
  `module_file`. `fs::DeviceFileSystem` gains module node and directory
  members and `attach_module_files`; `fs::CpuSysFileSystem` gains the device
  part (`PartKind`, `DevicePart`) and `attach_module_files`, so both
  constinit objects the distribution defines grow. `PosixService` gains
  `install_module_file` and `module_file_of`. `smp::LockRank` gains
  `module_files` (45).
- Display UAPI version 2: `/dev/displayN` moves from 226:N to 240:N
  (`OK_DISPLAY_NODE_MAJOR`, `fs::display_major`, `fs::drm_major`); records
  and requests are unchanged. `OK_UAPI_VERSION_MINOR` is 18.

The branch was developed over ABI94 and restacked onto 95 at merge. Every
exported marker, the exporter's validators and manifest, the compile-time
assertions and the SDK contract tests move to 95, refuse 84 to 94 and 96, and
keep refusing the older values they listed; the UAPI checks refuse 0.17 and
0.19. The OS requires 95 and 0.18.0.

ABI94 (`feat/gpu-k1`, GPU plan stage K1 rows 1, 2, 3 and 6, the module
import contract and the blocking contexts of rows 8 to 11, paired with OS
`feat/gpu-k1-sdk`) changes exported declarations against ABI93
(`git diff e1abcd8.. -- include/`, main with seat-input-queue and
systoolchain 0.1.1). UAPI stays 0.17.0: no UAPI header changes.

- Kernel memory for modules. New `ok/core/module_services.hpp`: 16 new
  kernel exports, `native_module_allocate` through `native_module_dma_coherent`
  (`module-services.md`). New `ok/memory/module_memory.hpp`: `ModuleMemory`,
  `ModuleMemoryUsage`, `DmaDirection`, `DmaHandoff`, `CacheOperation`,
  `DmaCachePolicy`, `DmaCoherentBuffer`. New `ok/arch/dma.hpp`: `DmaTraits`,
  `DmaCache`, `dma_maintain`, `dma_barrier`. `memory::PageKind` gains
  `module_page` (6), and `smp::LockRank` gains `module_pages` (71).
- Module loader. `NativeModuleLoader` changes:
  - it gains a `ModuleMemory` member (its layout changes), `module_memory()`
    and `memory_slot()`;
  - `bind` takes the slab and the direct-map offset;
  - `NativeModuleInfo` gains `requirements` and `memory`.

  A module that unloads holding kernel memory becomes `defunct`.
- Module imports. `ok/core/module_abi.hpp` gains `OK_MODULE_REQUIRES`,
  `native_module_requires_section` and `native_module_export_name_section`.
  The loader resolves a module's imports only from the kernel and the modules
  it requires, so a module ABI93 accepted that imports from another module
  without naming it is refused. The SDK manifest gains `module_import_profile`
  (`okmod-requires-v1`), and `tools/export_sdk.py` its readers and check
  (`native-module-loader.md`).

- Kernel virtual mappings (row 3). New `ok/memory/kernel_mappings.hpp`
  (`KernelMappings`, `KernelMapping`, `MappingAttribute`, `MappingKind`,
  `KernelWindow`, `KernelMappingBackend`, `KernelMappingUsage`,
  `KernelWindowState`) and `ok/arch/kernel_mappings.hpp`
  (`KernelMappingTraits`, `KernelMappingOps`, `KernelWindowEntry`, the
  x86_64 PAT helpers). Six new kernel exports, `native_module_vmap`
  through `native_module_kernel_translation`. `NativeModuleLoader` gains a
  `KernelMappings` member and `kernel_mappings()`; `NativeModuleInfo` gains
  `mappings`; a module that unloads with a live mapping becomes `defunct`.
  `smp::LockRank` gains `kernel_mappings` (69). On aarch64 the kernel's MAIR
  gains Normal non-cacheable (index 2) and Device-nGnRE (index 3), and every
  root links the window at entry 2.
- Blocking contexts (rows 8 to 11). `smp::LockRank` gains `module_rcu` (49),
  `module_workqueue` (51), `module_wait` (53), `module_tasks` (55) and
  `module_timers` (57).

The branch was developed over ABI88 and restacked onto 94 at merge, after
main took 89 to 93. Every exported marker, the exporter's validators and
manifest, the compile-time assertions and the SDK contract tests move to 94,
refuse 84 to 93 and 95, and keep refusing the older values they listed. The OS
requires 94. It still refuses every module-to-module import in
`tools/kernel_sdk.py module` until it adopts `check_module_imports`, which is
stricter, and none of its modules makes one.

ABI93 (`fix/seat-input-queue`, paired with OS `fix/virtio-input-queue`)
changes exported declarations against ABI92 (`git diff 0ba8c64.. -- include/`,
ext4-names-and-sockets over platform-power): in `ok/display/seat.hpp`
`display::input_queue_capacity` grows from 64 to 512 records, so
`Seat::InputSlot` and `Seat` grow (8 KiB of queue per input slot, 64 KiB for
the eight; seat0 is the kernel's `constinit` instance, not a module object),
and the new `input_drain_batch` and `input_drain_rounds` name the service
pass's existing bound of 16 batches of 16 records (`display-input.md`).
`ok_input_device_info.queue_capacity` reports the new value; no UAPI define,
record or number changes, so UAPI stays 0.17.0.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 93, refuse 84 to
92 and 94, and keep refusing the older values they listed. The OS requires 93.

ABI92 (`fix/ext4-names-and-sockets`) changes exported declarations against
ABI91 (`git diff b58c04d.. -- include/`, platform-power over
linux-desktop-abi): `DirectoryEntry::name`,
`VirtualFileSystem::Resolution::leaf`, `parent_for` and `Ext4Node`'s name
grow to 256 bytes (`name_capacity`), `DirectoryListing` holds
`directory_listing_capacity` (32) entries instead of 64, `RamNode` and
`FatNode` gain `list_from`, `Ext4FileSystem` gains `socket_inode`, and the
Linux directory codec's record capacity follows `name_capacity`
(`filesystem.md`). No UAPI header changes; UAPI stays 0.17.0.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 92, refuse 84 to
91 and 93, and keep refusing the older values they listed.

ABI91 (`platform-power`, paired with OS WT3.5 `feat/services-complete`)
changes exported declarations against ABI90 (`git diff df87483.. -- include/`,
linux-desktop-abi over shared-loader-support): `ok/arch/terminal_power.hpp`
gains `PowerMechanism`, `PowerRegisterWrite`, `PlatformPowerControls`,
`discover_terminal_power` and `install_platform_power`, `ok/boot/acpi.hpp`
gains `AcpiRegister`, `AcpiPowerControl` and `parse_acpi_power` (FADT and
`\_S5`), and `ok/boot/fdt.hpp` gains `FdtPsciConduit`, `FdtRegisterWrite`,
`FdtPowerMap` and `parse_fdt_power` (PSCI, syscon and GPIO lookups;
`platform-power.md`). The SDK manifest's terminal
power-off and reboot backends name each profile's platform control instead of
`unsupported`. No UAPI header changes; UAPI stays 0.17.0.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 91, refuse 84 to
90 and 92, and keep refusing the older values they listed. The OS requires 91.

ABI90 (`linux-desktop-abi`, the kernel side of OS WT3.2's compositor)
changes exported declarations against ABI89 (`git diff ad15455.. -- include/`,
shared-loader-support over main): `OpenFileDescription` gains `desktop`
(`ok/sched/desktop_objects.hpp`, new), `SchedulerState` gains the desktop
object table and its calls, `PollRequest` gains `EpollOutput`,
`SharedMemoryFiles` gains `resize` and `file_page` (sizes become bytes,
mappings need no seals), `UnixPathCall` gains `sendto` and `recvfrom`, and
new `ok/user/linux_desktop.hpp` and `ok/abi/linux_desktop.hpp`
(`desktop-abi.md`). `feat/linux-desktop-abi-2`, merged into it within the
same generation (timerfd, signalfd, edge-triggered and nested epoll), changes
`desktop_objects.hpp`, `SchedulerState` (timerfd/signalfd calls,
wake-sequence counters), `EpollOutput` (`edges`), both desktop headers and
`max_memory_areas` (64 to 128, so `ProcessResources`) again. No UAPI header
changes; UAPI stays 0.17.0.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 90, refuse 84 to
89 and 91, and keep refusing the older values they listed. The OS requires 90.

ABI89 (`shared-loader-support`, paired with OS WT3.1 `feat/shared-musl-loader`)
changes exported declarations against ABI88 (`git diff 92d4885.. -- include/`,
main with display-input); UAPI stays 0.17.0 (no UAPI header changes):

- Linux dynamic images. New `ok/abi/linux_dynamic_exec.hpp`
  (`DynamicExec<Profile>`, `DynamicImage`, `DynamicRole`) replaces
  `ok/abi/linux_dynamic_exec_x86_64.hpp` (`X86DynamicExec`,
  `X86DynamicImage`), which is removed.
- Private ELF admissions. `ok/user/native_mips_o32_elf_admission.hpp`,
  `ok/user/native_mips64_n64_elf_admission.hpp` and
  `ok/user/native_ppc32_elf_admission.hpp` gain `Linkage` and a defaulted
  `admit` parameter; `ok/arch/ppc/signal.hpp`'s
  `Ppc32ImageAdmission::inspect` passes it.
- Later in the same generation: `DynamicExec`
  admits an ET_EXEC main program without `PT_PHDR` (non-PIE C++ programs
  over musl) and a zero-fill-only `PT_TLS` whose offset is not congruent with
  its address; the PPC admission accepts the struct-return attribute
  (`Tag_GNU_Power_ABI_Struct_Return`); and `sched::max_memory_areas` grows
  from 16 to 64, which changes `MemoryMap` and with it `ProcessResources`.
- Behaviour visible to native code: Linux-personality `mmap`/`mprotect` admit
  `PROT_EXEC` (never with `PROT_WRITE`), and private file mappings may extend
  past EOF with inaccessible pages (`qualification/LINUX_DYNAMIC_LOADER.md`).

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 89, refuse 84 to
88 and 90, and keep refusing the older values they listed. The OS requires 89.

ABI88 (`display-input-uapi`, WT2.6) changes exported declarations against
ABI87 (`git diff f97e3aa.. -- include/`, feat/module-loader over main's
storage-durable at ABI86). ABI86 is `feat/storage-durable` (merged) and ABI87
`feat/module-loader`, which merges first; this branch sits on them as 88:

- Display and input mechanism. New `ok/display/device.hpp`
  (`ScanoutDevice`, `InputDevice` with `activate`/`deactivate`,
  `InputRecord`, `ScanoutMode`, the interface names `ok.display.scanout.v1`
  and `ok.input.device.v2` as internal-linkage constants, so a module keeps
  no vague-linkage copy of them, `lend_rescue_input`, `rescue_input_lent`) and
  `ok/display/seat.hpp` (`Seat`, `BufferRecord`, `BufferStorage`,
  `PresentResult`, `seat()`, `attach_module_scanout`,
  `attach_module_input`, `reclaim_rescue_console`).
- Filesystem nodes. New `ok/fs/display_node.hpp`; `fs::Node` gains the
  virtual `display_node()` (every node class's vtable changes);
  `DeviceFileSystem` gains the display, seat and input nodes and the input
  directory (its layout changes) and `max_root_entry_count`.
- Kernel exports. `display::lend_rescue_input` joins the module export
  table.
- Scheduler. `ThreadWaitReason` gains `device_read` (17, after
  smp-scaling's `cpu_hotplug`): a blocking display or input read, linked on
  the channel keyed by its node, which `SchedulerState::channel_reason` now
  lists; polls of display and input nodes watch the same channel.
- Later in the same generation: `Seat` gains the service pass, `revoke`,
  `take_revocation`, `revoked`, the readiness queries and
  `next_display_deadline`, plus the rescue chord constants;
  `OK_INPUT_MAX_DEVICES` and `fs::input_node_capacity` grow from 4 to 8
  (`/dev/input/event0..7`), which changes `DeviceFileSystem`'s layout;
  `ScanoutDevice` gains the virtual `mode_count`, `mode_at`, `active_mode`
  and `set_mode` (vtable change) and `Seat::set_mode` takes the caller and
  the clock. `OK_DISPLAY_IOC_SET_MODE` keeps its number and record and now
  accepts every listed mode.
- UAPI. `ok/uapi/display.h` and `ok/uapi/input.h` move from draft version 0
  to version 1 (`OK_DISPLAY_UAPI_VERSION`, `OK_INPUT_UAPI_VERSION`,
  `OK_SEAT_UAPI_VERSION`): `ok_display_info` grows (name, buffer count),
  `ok_display_vblank`, `OK_DISPLAY_IOC_WAIT_VBLANK`,
  `OK_DISPLAY_PRESENT_EVENT`, `OK_DISPLAY_MODE_SOFTWARE_VBLANK`, the device
  counts and input codes, and `ok_input_device_info.queued`. `syscall.h`
  gains `OK_EBUSY` and `OK_ENODEV`. The public UAPI stays 0.17.0: the two
  headers were already part of it as drafts with their own versions, which
  now carry the change (every record is size-prefixed and the kernel refuses
  a mismatched size), and the rest are compatible defines, as with ABI79 and
  ABI83.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 88, refuse 84,
85, 86, 87 and 89, and keep refusing the older values they listed. The OS
requires 88.

ABI87 (`module-loader`, WT2.5) changes exported declarations against ABI86
(`git diff 608d891.. -- include/`, main with storage-durable); UAPI stays
0.17.0 (no define, record or number changes). It was restacked onto 87 while
`feat/storage-durable` held 86 and merged first; `feat/display-input-*` moves
to 88:

- Native modules. New `ok/core/module_abi.hpp` (the module descriptor,
  `OK_NATIVE_MODULE`, `OK_MODULE_EXPORT`, `ModuleDeviceClass`,
  `NativeModuleContext` and the publish, withdraw and log calls) and
  `ok/core/module_loader.hpp` (`NativeModuleLoader`, `ModuleExportRecord`,
  `kernel_module_exports`, `ModuleDeviceRef`, `NativeModuleInfo`, loading by
  VFS path).
- Code publication. New `ok/arch/code_publication.hpp`
  (`arch::publish_kernel_code`, `published_code_pending` and the inline
  `synchronize_published_code` with its generation counters).
  `ok/smp/kernel_lock.hpp` (`bkl_lock`, `bkl_try_lock`), `ok/smp/bringup.hpp`
  (`receive_ipi`) and `ok/interrupt/irq_chip.hpp` (`IrqRouter::drain`, before
  handler calls) call it; on x86_64, aarch64 and rv64 it synchronizes
  instruction fetch with code published since the CPU last did.
- Interrupts. `ok/interrupt/irq_chip.hpp` gains
  `IrqRouter::handlers_within` (no layout change) and
  `ok/interrupt/platform.hpp` `platform_irq_handlers_within`.
- SDK manifest. `module_profile` (`okmod-elf-rel-v1`), `module_cxxflags`,
  `module_ldflags` and `module_exports` (`module/exports.txt`, the kernel
  export table's linkage names). Adding an export widens the module ABI. The
  table includes `interrupt::wait_for_line` and the lock machinery's shared
  state (`smp::lock_violation_handler`, `cpu_modes`, `spin_service`,
  `lock_stat_cpus`, `check_cpus`, `lock_debug_cpus` in debug builds), which the
  new `ok/core/kernel_state.hpp` (`OK_KERNEL_STATE`) declares extern in module
  builds (`-DOK_NATIVE_MODULE_BUILD` in `module_cxxflags`).

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 87, refuse 84, 85,
86 and 88, and keep refusing the older values they listed. The OS requires 87.

ABI86 (`storage-durable`, WT2.4) changes exported declarations against ABI85
(`smp-scaling`; `git diff 65fe7cc.. -- include/`); UAPI stays 0.17.0 (no
define, record or number changes). It was planned as 85 alongside
`feat/smp-scaling`, which merged first and holds 85; this branch restacked
onto 86. Module-loader moves to 87 and display-input to 88.

- ext4 writer. `ok/fs/ext4/layout.hpp`: `Ext4FileSystem` gains the durable
  (journalled) profile: the public `durable_report()` and the
  `Ext4WriterProfile`/`Ext4DurableReport` types; private journal, transaction
  (64 staged blocks), checksum-seed, hash-seed and feature state change the
  object's size and layout; `finish_operation` takes the action's outcome, so
  the inline `operation` template commits or aborts the transaction; `map`
  takes an optional owner for extent-block checksum verification; the private
  directory helpers take the directory's inode number.
  The same generation also carries the write-back, batching and seal work:
  `Ext4MountOptions` gains `page_memory`, `cache_pages`, `batch_operations`
  and `batch_seconds`; `Ext4DurableReport` gains batching, write-back, staged
  and frozen fields; `Ext4FileSystem` gains `commit_due()`, `retain_root()`
  and `freeze_clean()` and a mounted-root retention domain (layout change);
  `Ext4Node` holds a `FilePageCache` (touched only under the filesystem's
  `fs_provider` gate). `ok/fs/page_cache.hpp` adds `set_storage_page_memory()` and
  `storage_page_memory()`; `ok/fs/mount_retention.hpp` lets `Ext4FileSystem`
  issue mounted-root references.
  Later in the same generation: `commit_due(u64 now_ns)` replaces
  `commit_due()`; `ok/fs/page_cache.hpp` adds `StorageHousekeeping`,
  `set_storage_housekeeping()` and `run_storage_housekeeping()`;
  `ok/arch/execution.hpp` adds `release_idle_tables()` and
  `ok/arch/execution_spaces.hpp` `SpaceTable::release_idle()`; the D11
  format work changes the private layout of `Ext4FileSystem` (1024-group
  layout table, descriptor size, orphan file, largedir). No new number.
- Behaviour. A volume with an internal journal is now mounted by the durable
  writer (JBD2 ordered mode, recovery, orphan list, `metadata_csum`, extent tree
  growth, htree directories); volumes without one keep the legacy writer.
  Journalled disks previously refused by `Ext4FileSystem` are accepted.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 86, refuse 84, 85
and 87, and keep refusing the older values they listed.

ABI85 (`smp-scaling`, the P2 follow-up to WT2.1) changes exported
declarations against ABI84 (`git diff 788ada8.. -- include/`); UAPI stays
0.17.0 and no UAPI header changes. It was planned as 84 alongside
`feat/net-config`, which merged first and holds 84; this branch restacked
onto 85.

- Locks. `ok/smp/lock.hpp` renumbers `LockRank` into one global order with
  class B (serving) ranks below 30 and class A (spin) ranks from 30 up, adds
  `FineLock`/`UpLock`, `lock_as`, the class checks and the check counters;
  the new `ok/smp/gate.hpp` exports `ServingGate` and `SharedGate`.
  `ok/smp/kernel_section.hpp` is replaced by `ok/smp/kernel_work.hpp` (mode
  bits, free-work and fine-lock evidence, `require_bkl`/`check_bkl`); the
  section records, drains and admission are gone. `ok/smp/kernel_lock.hpp`
  gains the frozen-check hook, `ok/smp/bringup.hpp` the user windows,
  `quiesce_root` and the hotplug turn, and the new `ok/smp/hotplug.hpp` the
  user hotplug records.
- Scheduler. `ok/sched/scheduler.hpp` changes its layout throughout: the new
  `ok/sched/task_table.hpp` (fixed process slots with `task` locks, pins,
  `ThreadHandle`), `wait_hash.hpp` and `group_quiesce.hpp`, and the indexed
  deadline tree in `active_tree.hpp`;
  per-CPU `CpuSlot`s, run queues with closed flags and count mirrors,
  per-thread affinity, the broken-affinity ring and an atomic online mask.
  `ok/sched/resources.hpp` adds the `files` and `mm` locks and the address
  space gate.
- Files and devices. `ok/fs/vfs.hpp` adds `Node::append`, the provider gates
  and the namespace gate; the new `ok/fs/sysfs.hpp` and
  `ok/fs/control_node.hpp` export the CPU attribute tree. The ext4, FAT and
  simplefs headers take their per-filesystem gates; `ok/interrupt/irq_chip.hpp`
  adds the router's running flag and unbind wait.
- Memory. `frames.hpp`, `slab.hpp`, `object_pool.hpp`,
  `kernel_entry_stack_pool.hpp`, `native_page_pool.hpp` and
  `native_shared_files.hpp` take their allocator locks; the new
  `ok/user/uaccess.hpp` exports the user-access protocol and
  `ok/user/cpu_control.hpp` the cpuN/online write.
- Network. The new `ok/net/service_gate.hpp` and `transmit_backlog.hpp`;
  `tcp_stream_checked.hpp` and `tcp_stream_wait.hpp` change; `Kernel` gains
  the `net_stack` lock and the transmit backlog.
- Native syscalls. `ok/syscall/syscall.hpp` numbers `sched_setaffinity`,
  `sched_getaffinity` and `getcpu`. `ok/driver/abi.hpp`'s `OkMutex` holds an
  atomic flag.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 85, refuse 84 and
86, and keep refusing the older values they listed. The OS requires 85.

ABI84 (`net-config`, a WT2.3 follow-up) changes exported declarations against
ABI83 (`git diff 770b264.. -- include/`); UAPI stays 0.17.0 (no define,
record or number changes):

- Interface. `ok/net/interface.hpp`: `EthernetInterface` gains `name`
  ("eth0") and `index` (1), `up`, `ipv4_address`, `set_ipv4`, `clear_ipv4`,
  `add_route4`, `remove_route4`, `set_up` and `broadcast`; a private
  administrative-state flag changes its layout. `receive` delivers limited
  broadcasts without an IPv4 address, `routable` excludes a directed
  broadcast, `output` refuses a non-local IPv4 source and the interface
  being down.
- UDP. `ok/net/native_udp.hpp` adds `NativeUdpOptions`, `NativeUdpRoute`,
  `route`, `options` and `set_options`; the private socket record gains the
  options (layout change). `bind` no longer refuses ports below 1024,
  `configure(InterfaceConfig)` accepts a configuration without IPv4, and the
  IPv4 source follows the interface's current address.
- Linux tables. `ok/abi/linux_tcp_data.hpp` gains `tcp_so_broadcast`,
  `tcp_so_bindtodevice` and `tcp_sol_udp`.
- Interface ioctls. New `ok/abi/linux_interface_ioctl.hpp` (request
  numbers, flags, per-profile ifreq, ifconf and rtentry layouts) and
  `ok/user/linux_interface_ioctl.hpp` (the request handler);
  `ok/user/linux_bootstrap.hpp` routes socket interface ioctls to it and
  translates EADDRNOTAVAIL, ENETDOWN and ENETUNREACH for MIPS.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 84, refuse 83 and
85, and keep refusing the older values they listed. The scaling changes followed in ABI85.

ABI83 (`net-socket-options`, a WT2.3 follow-up) changes exported declarations
against ABI82 (`git diff fd8abee.. -- include/`); UAPI stays 0.17.0 and only
gains defines:

- Streams. `ok/net/native_tcp_stream.hpp` adds `TcpSocketState` and
  `TcpSocketOptions`; `TcpStreamSnapshot` appends `state`, `automatic` and
  `options`, and the private stream record gains them, which changes the
  service layout. `NativeTcpStreamService::bind` takes an `automatic` flag
  (default false), and the service gains `mark_connected`, `disconnect` and
  `set_options`; `connect` and accept set the socket state.
- Endpoints. `EndpointTable` exports `send_bytes` and `receive_bytes`.
- Linux tables. `ok/abi/linux_tcp_data.hpp` gains the per-profile
  `tcp_so_reuseaddr`, `tcp_so_keepalive`, `tcp_so_sndbuf`, `tcp_so_rcvbuf`,
  `tcp_so_acceptconn`, `tcp_so_protocol`, `tcp_so_domain` and
  `tcp_errno_enoprotoopt`, and `tcp_sol_tcp` and `tcp_nodelay`.
- UAPI defines. `ok/uapi/syscall.h` adds `OK_ENOPROTOOPT`,
  `OK_SO_REUSEADDR`, `OK_SO_KEEPALIVE`, `OK_SO_SNDBUF`, `OK_SO_RCVBUF`,
  `OK_SO_ACCEPTCONN`, `OK_SO_PROTOCOL`, `OK_SO_DOMAIN` and `OK_TCP_NODELAY`;
  no existing value or record changes.

Every exported marker, the exporter's validators and manifest, the
compile-time assertions and the SDK contract tests move to 83, refuse 82 and
84, and keep refusing the older values they listed.

ABI82 (`net-socket-gaps`, the WT2.3 follow-up) changes exported declarations
against ABI81 (`git diff 5815814.. -- include/`); UAPI stays 0.17.0:

- Status. `StatusCode` appends `connection_refused` after `no_device`, with
  `Status::connection_refused` (ECONNREFUSED).
- ICMP. `ok/net/icmp.hpp` gains `IcmpErrorKind`, `IcmpErrorClass`,
  `classify_icmp_error<Family>`, `IcmpQuote<Family>` and `icmp_quote<Family>`.
- TCP. `tcp::Failure` appends `host_unreachable`, `network_unreachable`,
  `prohibited` and `protocol`. `tcp::Snapshot` appends `error_pending`.
  `tcp::Connection` gains `icmp_error` and `take_error`, a remembered soft
  error and a reported flag, which change its layout. `EndpointTable` gains
  `icmp_error` and `take_error`, and `NativeTcpStreamService` gains
  `take_error`.
- Executor and waits. `TcpEthernetState` appends `icmp_errors`, and
  `NativeTcpEthernetExecutor` gains its ICMP counter. `TcpStreamWaits` gains
  `watch` and `set_foreign_notice` and the notice members, which change its
  layout. The new `ok/net/tcp_stream_poll.hpp` exports
  `native_tcp_descriptor_readiness`.
- UDP. `NativeUdpReadiness` appends `error`. `NativeUdpService` gains
  `icmp_error` and `take_error`, and its socket record gains `refused`.
- Linux tables. `ok/abi/linux_tcp_data.hpp` gains the per-profile
  `tcp_errno_ehostunreach`, `tcp_errno_enetunreach`, `tcp_errno_eacces` and
  `tcp_errno_eproto`.

feat/tty-jobctl took 81, so this branch takes 82. Every exported marker, the
exporter's validators and manifest, the compile-time assertions and the SDK
contract tests move to 82, refuse 81 and 83, and keep refusing the older
values they listed.

ABI81 (`feat/tty-jobctl`, WT2.2) changes exported declarations against
ABI80 (`git diff 931f252.. -- include/`):

- Status and filesystem. `StatusCode` gains `no_device` (ENXIO) and
  `Status::no_device`. `fs::Attribute` gains `special_device` and
  `FileAttributes` gains `special` (a device node's own number, `st_rdev`).
  `fs::Node` gains the virtual `terminal_node()` (the one new virtual: the
  terminal provider boundary of device nodes), and the new
  `ok/fs/terminal_node.hpp` exports `TerminalNodeKind`, `TerminalNode` and
  `TerminalNamespace`. `ok/fs/devfs.hpp` changes the device filesystem layout
  (`/dev/tty`, `/dev/console`, `/dev/ptmx`, `/dev/pts/N` and
  `attach_terminals`), and `VirtualFileSystem` gains the terminal namespace
  attachment and `filesystem_device`.
- Descriptions and PTYs. `OpenFileDescription` gains `terminal_origin`.
  `RawPtyTable` changes its `Pair` and `Audit` layouts (per-endpoint open
  counts, dormant slaves, locks, the slave terminal with its N_TTY state),
  `read`/`prepare_read` gain a `nonblocking` argument, and it gains
  `create_multiplexed`, `admit_open`, `set_locked`, `index`, `flush`,
  `input_pending`, `write_progress`, `read_state` and `ReadTimer`.
  `ok/sched/terminal.hpp` (`BasicTerminal`/`Terminal`, `TerminalLdisc`,
  `TerminalRef`, `TerminalSubject`, `TerminalJobFacts` and the signal
  outbox) and `ok/sched/terminal_open.hpp` (`TerminalOpenRequest`,
  `TerminalOpenResult`, `TerminalStatus`) are new.
  `ok/sched/console_control.hpp` extends `ConsoleControlOperation` after its
  first four values with twelve operations (termios get/set/drain/flush,
  `TCSBRK`, `TCFLSH`, window get/set, `detach`, `FIONREAD`, PTY number and
  lock) and `count`, and exports `TerminalRequest`/`TerminalReply`.
  `ConsoleInputLease` loses its 256-byte buffer and `input`, `read`,
  `readable` and `buffered` (console input lives in the console terminal's
  N_TTY) and gains `admit`, which changes its layout.
- Scheduler and processes. `SchedulerState` gains the terminal storage and
  namespace, the console terminal, controlling-terminal and job-control
  members (`stop_process`, `continue_process`, orphaned-group queries, hangup
  bookkeeping, PTY read/write state and terminal control) and the static
  `child_group_wait_key`. It drops `console_control(op, value)`,
  `read_console` and the old `ConsoleTerminal` record (replaced by a
  `Terminal`); `console_input` now returns `TerminalLdisc::Input`, and
  `prepare_pty_read` gains timer arguments. The new
  `ok/sched/job_control.hpp` exports `JobControlState`, `JobMember` and
  `job_group_orphaned`; `ProcessControlBlock` gains `job_`,
  `ctty_detached_`, `hangup_old_foreground_` and `hangup_terminal_`, and
  `ThreadControlBlock` gains `terminal_gate_mark`. `ThreadWaitReason` gains
  `job_control`, `ChildExitStatus` gains `stopped`/`continued` (CLD codes 5
  and 6), and `ChildWaitRequest` gains `group`, `exited`, `stopped`,
  `continued`, `nowait`, `idtype` and `raw_options`. `PosixService` replaces
  `console_control_descriptor` and `console_control` with
  `terminal_descriptor`, `terminal_check`, `terminal_control` and
  `terminal_file_status`, and `posix::o_NOCTTY` is new.
- Signals, waits and dispatch. `SignalDelivery::Result` inserts `stop`
  before `unsupported`/`corrupt`, which renumbers both; a default stop is
  consumed as `stop` instead of refused. The `deliver_directed_signal`
  blocked-admit callable (`RejectDirectedBlockedWait`) takes a third
  `i32 signal` argument, so a two-argument ABI80 callback no longer
  compiles; the new `continue_signal_permitted` adds the SIGCONT session
  exception, and STOP/TSTP/TTIN/TTOU/CONT are no longer refused with -95.
  `ProcessSignalSender` gains `session`, and `send_process_group_signal`
  admits every signal number instead of only 0, 9 and 15.
  `SignalActionCodec` takes its numbers from `job::linux_numbering` and gains
  the hup/tstp/ttin/ttou numbers, `default_stop`, `stop_or_continue` and
  `interrupts`; `LinuxSleepInterruption` skips default stops through
  `interrupts`. `SignalInfoCodec` encodes CLD codes 5/6 and accepts SI_KERNEL
  terminal signals (`kernel_terminal_signal`), and `PendingSignalInfo`
  accepts CLD codes 5/6. `RestartAdapter::Family` gains `terminal_control`
  (the requests Linux runs `tty_check_change` for). `child_wait_key` and
  `ChildWaitReport` are new in `ok/user/native_child_wait.hpp`.
  `console_control::dispatch` takes a `TerminalCodec` (new concept;
  `NativeTerminalCodec<BigEndian>`) instead of `bool BigEndian`, gains a
  `Check` callable and reorders its parameters to describe, check, copy-in,
  control, writable, copy-out; `terminal_request_gate` and
  `terminal_request_done` are new.
- New terminal headers. `ok/tty/termios.hpp` and `ok/tty/n_tty.hpp` (the
  N_TTY template), `ok/user/job_control_signals.hpp`, and the generated Linux
  tables at codec revision 3 (`native_tty_linux_codec_revision`;
  `ok/abi/linux_profile_data.hpp`: `Error` gains `e_nxio` and `e_nospc`
  before `count`, `ProfileData` gains `tty_ioctls`, `termios` and
  `termios_slots`, plus the termios name tables;
  `ok/abi/linux_termios.hpp`: `TerminalIoctl`, `TerminalArgument`,
  `TermiosCodec` and `TtyIoctlCodec`), plus `O_NOCTTY` in the Linux open
  codec and `st_rdev` in the stat codec.
- Markers. `native_pty_profile` v2, `native_console_control_profile` v2,
  `native_sessions_profile` v4, `native_group_signal_profile` v3 and
  `native_console_input_profile` `...-ntty-compat-default-v2` change; the new
  `native_tty_profile` v1 and `native_job_control_profile` v1 are exported
  and listed in the manifest (`docs/modules/tty.md` section 13).
- UAPI 0.17.0: the new `ok/uapi/termios.h` and `ok/uapi/job_control.h`, the
  terminal ioctl requests, `OK_PTS_*`, `OK_O_NOCTTY`, `OK_EINTR`, `OK_ENXIO`,
  `OK_ENOSPC` and the session, console control, TTY and job-control
  versions in `syscall.h`; `signal.h` is unchanged.

Every exported module marker, the SDK manifest and the OS consumer declare 81
and refuse 80 and 82.

ABI80 (`feat/smp-bringup`, WT2.1) changes exported declarations against
ABI79 (`git diff 050aa8e.. -- include/`):

- New headers. `ok/smp/cpu.hpp` (`current_cpu`, the hosted `ScopedHostedCpu`),
  `ok/smp/lock.hpp` (`LockRank` with `big_kernel`, `ofd_position`,
  `fs_provider`, `scheduler`, `run_queue`, `wait_queue`, `ipi`, `tlb`,
  `arch_spaces`, `memory`, `irq_router`, `realtime_clock`,
  `monotonic_clock` and `console`; `RankedSpinLock`/`RankedSpinGuard` with
  debug order checks, an order-checked `try_lock` and a `lock` that reports
  whether it waited; per-CPU mode words, `SpinningScope`, `spin_service`, the
  gate hold helpers and `lock_debug_depth`), `ok/smp/kernel_lock.hpp`
  (`kernel_lock`, `bkl_lock`, `bkl_try_lock`, `bkl_unlock`, `BklGuard`,
  `bkl_mark_work`, per-CPU accounting), `ok/smp/kernel_work.hpp` (mode bits,
  free-work and fine-lock evidence counters, `require_bkl`/`check_bkl`,
  `check_owner_or_bkl`, `serve_while_polling`, the free-call retry request), `ok/smp/bringup.hpp` (`CpuRecord`, the online and
  started masks, IPI reasons, `start_secondary_cpus`, `stop_secondary_cpu`,
  `restart_secondary_cpu`, `HotplugStatistics`, `ok_smp_secondary_main` and
  the weak `ok_smp_secondary_step`/`ok_smp_cpu_leaving` hooks),
  `ok/arch/smp.hpp` (per-profile discovery, start, IPI, stop, park, abandon and
  `clock_sync_name`), `ok/boot/cpu_topology.hpp` (`CpuTopologyMap`,
  `CpuStartMethod`), `ok/boot/acpi.hpp` (RSDP and MADT parsing,
  `MadtInterrupts`), `ok/sched/run_queue.hpp` (`ThreadRef`, `CpuRunQueue`;
  `ProcessId`/`ThreadId` move here from `scheduler.hpp`) and
  `ok/user/linux_file_io.hpp` (the Linux regular-file I/O and clock helpers
  that moved out of `linux_bootstrap.hpp`, shared with the free file path).
- Concepts and arch operations. `ArchitectureInstructions` requires
  `save_and_disable_interrupts`, `restore_interrupts`, `spin_pause` and
  `cpu_index`, so an instruction type that met the ABI79 concept no longer
  does; `ArchOperations` forwards them. `smp::SpinLock` spins with
  `spin_pause`; `CpuState` gains `stopping` and `CpuTopology` `mark_offline`.
  `boot::parse_fdt_cpus` and `FdtCpuFlavor` are new. The platform clock
  contract allows lock-free monotonic reads on any CPU of the SMP profiles;
  `arch::set_realtime_now`, `time::commit_realtime_setting` and
  `user::check_realtime_setting`/`set_realtime_checked` are new.
  `arch::execution` gains `user_word` and `rebind_owned_capture`, and
  `SpaceTable` takes a fixed slot count (`fixed_space_slots`).
- Scheduler and kernel. `ThreadControlBlock` gains `on_cpu` and
  `queued_cpu` (`no_cpu`); `SchedulerState` gains per-CPU run queues
  (`enqueue_thread`, `dequeue_thread`, `select_cpu`, `run_queue`),
  `mark_on_cpu`/`clear_on_cpu`, `set_online_cpus`, `offline_cpu`/
  `online_cpu`, `online_cpus`, `preflight_replace_image`, `resources_owner`
  and the description position locks (`DescriptionPositionLock`,
  `DescriptionPositionGuard`, `position_lock`);
  `thread_running_on_other_cpu` becomes a static taking a thread, and
  `activate`, `activate_thread` and `exit_thread` default to the current
  CPU. `KernelEntryConfig` gains `start_secondary_cpus` and `Kernel` gains
  `publish_cpu_topology`. `KernelEntryStackPool` keeps one active slot per
  CPU and gains `lease_top`, `validate_active` and `active_on`;
  `ObjectPool` checks a provider's `check_caller`.
- Interrupts. `ok/interrupt/irq_chip.hpp` adds `RoutableIrqChip`; the router
  binds a line to a target CPU and gains `retarget`, `follow`,
  `retarget_away` and `target`, and `top_half` reports whether it claimed
  the line. `platform.hpp` gains `idle_until_interrupt`,
  `platform_irq_cpu_statistics`, `platform_irq_target`,
  `retarget_platform_irq`, `retarget_platform_irqs_away`,
  `serve_local_interrupts`, `lock_kernel_serving_interrupts` and
  `ok_interrupt_wake`.
- Filesystem, POSIX and syscalls. `fs::Node` gains the virtual
  `concurrent_io` (a vtable change for every provider), which ext4 nodes
  answer with their operation gate. `PosixService` gains
  `bind_section_caller`/`unbind_section_caller` and
  `node_position_lock`/`read_held`; `ok/syscall/syscall.hpp` gains
  `dispatch_callers`.
- Native runtime. `BackendCapture` takes an entry hook (`Entry`,
  `set_entry`), enters through canonical-record pointers that it re-resolves
  after the user window, and its `Observation` names `pid`/`tid`.
  `native_entry_stacks.hpp` splits replacement into `prepare_entry_stacks`
  and `commit_entry_stacks` around an `EntryStackPlan`;
  `VfsStatContinuation` gains `preflight_prepare`.
  `ok/user/robust_futex.hpp` replaces `SerializedRobustAccess` with
  `RobustAccess` (indivisible `load32` and `compare_exchange32`), the futex
  wake operation exposes `argument()`, and the futex wake-operation and
  requeue SDK profiles move to their v2 strings with `smp_atomic = 1`.

The public UAPI is unchanged. Every exported module marker, the SDK manifest
and the OS consumer declare 80 and refuse 79 and 81.

ABI79 (`feat/net-core`, WT2.3) changes exported declarations: the new
`ok/net/ip.hpp`, `icmp.hpp`, `neighbour.hpp`, `route.hpp`, `interface.hpp`,
`address.hpp`, `tcp_congestion.hpp` and `probe.hpp`; `Kernel` gains the
`EthernetInterface` and `LinkProbe` members and `activate_network`;
`KernelExtension` gains `network_interface` and `network_probe`.
`tcp::Endpoint` holds a `net::IpAddress`, `tcp::Connection` takes a
`CongestionControl` policy and its `Snapshot` gains the congestion, flight,
out-of-order and recovery fields; `EndpointTable` gains `take_changed` and its
packet capacity covers an IPv6 header. `NativeUdpService` sockets carry a
`Family`, its address parameters, binding, peer and datagram snapshots use
`IpAddress`, `NativeUdpFrameKind` gains `unbound` and the service gains
`take_changed`. `sched::WaitQueue`
gains `enlist`, `notify` and `prune`, the legacy process-granular queue
becomes `sched::PidWaitQueue`, and `TcpStreamWaits` gains `stats`. The public
UAPI stays 0.16 with a compatible addition: `OK_AF_INET6` and
`ok_sockaddr_in6`. `TcpStreamSnapshot` gains the socket family, the stream
`open` calls take it, and `ok/abi/linux_udp_address.hpp` gains the
`sockaddr_in6` codec and `encode_socket_name`. Every exported module marker,
the SDK manifest and the OS consumer declare 79 and refuse 78 and 80.

ABI78 (`feat/irq-wait-time`, WT1.2) changes exported declarations:
`ok/interrupt/irq_chip.hpp` replaces the scaffold with the `IrqChip` concept and
`IrqRouter<Chip>` (top half, bottom-half drain, shared lines), and the new
`ok/interrupt/platform.hpp` exports the boot-CPU interrupt service
(`start_platform_irqs`, `bind_platform_irq`, `wait_for_interrupt`, statistics),
the `EventSource` calls, `record_timer_latency`/`timer_latency`,
`count_device_wait`, and the board routing `virtio_mmio_line`/`pci_intx_line`.
`sched::WakeSource` moves to `ok/sched/wait_registration.hpp` and gains `poll`;
`Scheduler::complete_wait`, `wake_waiters` and `console_input`, the TCP wait
`poll`, `ok_userland_input` and `user::native::input` take a wake source, and
`ok_userland_idle`, `user::native::idle` and `report_interrupts` are added.
`TrapKind` gains `interrupt`. `sched::PendingSignalInfo` gains the timer id,
overrun and value (40 bytes, 36 on 32-bit ABIs), with the matching signal frame
`Info` fields and `native_signal_info.hpp` offsets; the generated Linux tables
add the interval timer calls, with `ok/abi/linux_timer.hpp`,
`ok/time/interval_timer.hpp` and `ok/time/latency_histogram.hpp` new.
`arch::clock_frequency()` is added, and the qemu_virt input drivers gain
interrupt acknowledgement. The public UAPI stays 0.16. Every exported module
marker, the SDK manifest and the OS consumer declare 78 and refuse 77 and 79.

ABI77 (`feat/linux-personality`, with `fix/ext4-node-cache` and
`fix/mips-signal-resume`) changes exported declarations: `StatusCode` gains
`exec_format` and `argument_list_too_long`, `fs::TimestampSource` gains
`kernel_fixed`, `fs::Node` gains the `list_from`, `set_times` and
`filesystem_statistics` virtuals with `TimestampChange` and
`FilesystemStatistics`, `ok/fs/devfs.hpp` adds `DeviceFileSystem`, the generated
Linux profile tables route uname, sysinfo, link, symlink, the chown family,
vfork, statfs and utimensat, and `PosixService` gains `utimensat`, `statfs` and
paged directory enumeration. The ext4 node caches evict (`Ext4InodeLifetimeTable::forget`
and private eviction members, no layout change), and the MIPS signal capture
kinds `timer_non_bd`/`timer_bd` become `interrupted_non_bd`/`interrupted_bd`.
The public UAPI stays 0.16. Every exported module marker, the SDK manifest and
the OS consumer declare 77 and refuse 76 and 78.

ABI76 (`refactor/ext4-layout`) changes the exported ext4/JBD2 header set: the
85 slice headers of `ok/fs/` become the eight modules `ok/fs/ext4/{journal,
layout,extent,alloc,dir,txn,recovery,mount}.hpp`, the partial class bodies move
to `ok/fs/ext4/detail/`, and `src/fs/ext4_rename_plan.hpp` is removed. No
declaration, layout or generated code changes; the two ext4 SDK profile markers
keep their paths. The public UAPI stays 0.16. Every exported module marker, the
SDK manifest and the OS consumer declare 76 and refuse 75 and 77.

ABI75 (`feat/mm-general`) changes exported memory and process layouts:
`KernelConfig` carries the discovered `PhysicalMemoryMap` instead of a fixed
region array; `FrameAllocator` metadata is caller-owned with one
`PageDescriptor` per frame (`ok/memory/frames.hpp`); `NativePagePool` keeps its
registry in those descriptors and gains the shared-allocator activation and
`retain_copy`; `PageMapping` gains the `copy_on_write` record bit and
`ok/arch/execution.hpp` adds `remap` and the write-resolver hook for
copy-on-write fork, with `MappingPages::replace`; `MappingView` is one
contiguous ascending record span with `find()`, `max_address_spaces` and
`max_native_mappings` give way to `user_window_pages`, backends take table
storage through `allocate_table_pages`/`release_table_pages` and report
`OwnershipReport::table_pages`; `MappingPages` keeps contiguous record and
token runs with retirement bytes; `NativePagePool` adds kernel-object runs and
`FrameAllocator::allocate_contiguous` an alignment; the shared-file profile
moves to v3 without fixed file or page counts; the software VM model leaves
`ok/memory/memory.hpp` for the kernel tests;
`MemoryManager` owns the kernel `SlabAllocator`; `fs::Node` gains the
`page_cache()` virtual slot; `ProcessResources` gains `MemoryLimits`; the boot
headers add the LoongArch EFI and Malta board protocols. The public UAPI stays
0.16. Every exported module marker, the SDK manifest and the OS consumer declare
75 and refuse 74 and 76.

Earlier generations, kept for readers of archived qualification records. None of
them can consume a current SDK.

ABI69 is the development cohort for the shutdown lifecycle and exported object
layout changes. Rebuild native modules and distribution extensions with its exact
SDK. ABI68 binaries are incompatible. Native UAPI0.10.0 adds original-init scalar
power PREPARE/COMMIT; its queued acknowledgement does not certify clean shutdown.

ABI 2 added filesystem node lifetime, mutation and synchronization operations
and block-device flush support. ABI 3 extends the filesystem node virtual
interface for rename, hard links and directory path reconstruction, and adds
retained working-directory state to process resources. ABI 4 adds object-based
pathname resolution and changes physical-frame ownership/accounting layouts.
ABI 9 added fallible VFS metadata and child-lookup virtual slots; ABI 8 supplied
owned boot-register capture. ABI 10 added retained large-file descriptor state
and atomic CLOEXEC duplication. ABI 11 changed the exported Linux ProfileData
layout for pipe/seek; ABI 12 added sleep and ABI 13 added poll/open. ABI 14 added positional/select operations, select wait outputs and qualified
filesystem attribute records. The native UAPI remained 0.4.0 through checked,
deterministic field projection. Rebuild native extensions against
the matching SDK; older generations cannot be reused. SDK manifests carry the
same ABI generation, and the OS rejects a mismatched generation before linking.
This native C++ ABI generation is separate from the public user-space UAPI
version and the SDK manifest schema.

The private ABI57 successor adds the AF_UNIX outbound buffer to the canonical
open-file description while preserving TCP ownership. Exported module, ext4,
UDP and TCP markers and the SDK manifest must all declare 57; the exporter
and OS consumer reject stale 56 and future generations. Its public UAPI is
0.7.0 and manifest schema1. Rebuild every native extension from the exact
architecture/mode/compiler SDK. Prior executed ABI generations remain
historical evidence, and metadata checks do not qualify runtime code loading.

ABI58 adds bounded UNIX stream rights records, move-only prepared receive reservations and canonical queue-reference accounting. It retains the earlier TCP, UDP and mounted ext4 mechanisms. Immediate native/Linux message adapters and hosted models do not establish blocking/general SCM_RIGHTS or an isolated desktop. SDK export and the OS consumer require matching ABI58 markers.

The private ABI61 successor reserves matching module and SDK markers for bounded
legacy ext4 writes on checksum-v3 media with an optional revoke bit. Actual
active revoke records remain refused. Linux UAPI remains 0.7.0; this source
change does not qualify target execution or persistent Notes durability.

# Drivers

Drivers derive from `ok::driver::Driver` and are managed by `DriverManager`.
Driver registration is constrained by the `KernelDriver` concept.

Built-in drivers:

- `ConsoleDriver`: appends output to an in-memory console buffer.
- `TimerDriver`: counts timer ticks.
- `NullBlockDriver`: accepts writes and returns zero-filled reads.
- `RamBlockDriver`: exposes a writable fixed-size RAM disk through the generic
  `BlockDevice` sector API for SimpleFS.
- `VirtioBlockDriver` binds a PCI identity in the diagnostic model.
  Its block operations copy bytes from and to `storage_` in
  `src/driver/block.cpp`. They issue no disk requests.

- `FramebufferDisplayDriver`: exposes a simple 32-bit RGBA framebuffer with
  clear, pixel, rectangle, GUI-frame present, GUI-pixel fallback, text-line, and
  checksum operations. Kernel boot writes
  Linux-style startup lines through this driver so `qemu-window-test` can show
  the same debug output that the QEMU checker validates. The GUI compositor also
  targets this logical framebuffer before the driver delegates frame presentation
  to platform code such as ramfb. The backend tag can be `memory_framebuffer`,
  `vga_text`, `ramfb`, or `virtio_gpu_pci`, and the driver reports whether GUI
  frame composition should use CPU-side render worker threads.
- `VirtioGpuPciDisplayDriver::present` checks state, binding and the
  framebuffer checksum. It increments a frame counter. See
  `src/driver/display.cpp` for this model and [display](display-input.md)
  for scanout through a driver.
- `KeyboardDriver`: decodes PS/2 set-1 scancodes into key events and ASCII
  characters in polling or interrupt mode.
- `Ps2MouseDriver`: queues PS/2 mouse packets for pointer/button input.
- The native PCI service enumerates hardware and provides exclusive
  function claims, BAR mappings, DMA and interrupts to modules.
- `PciBusDriver`: records PCIe configuration-space style device identities and
  exposes enumeration to the kernel. Its emulated xHCI controller
  exercises enumeration.
- `UsbXhciControllerDriver`: owns the USB controller layer and exposes attached
  USB device descriptors.
- `UsbHidKeyboardDriver`: translates USB HID keyboard reports into kernel key
  events and ASCII input.
- `UsbHidMouseDriver`: translates USB HID mouse reports into pointer packets.

Driver I/O mode is represented by `IoMode` with polling, interrupt, and DMA
variants. The current x86 boot image uses polling for the early keyboard path;
the mode field is already part of `KernelConfig` so interrupt-backed drivers can
be enabled without changing the generic kernel entry.

## Diagnostic disk storage

The RAM and VirtIO models keep 512 and 8,192 sectors of 512 bytes. Each
has an inline 4 KiB page for the SimpleFS header and directory. Other
pages read as zero until written. The driver owns up to 63 or 1,023
additional pages, respectively, from the boot memory manager's slab.
Stop and restart preserve contents. Clear and destruction return the pages.

The caller serializes transfers, as it does for the device counters.
A write reserves all missing pages first. Failure returns the new pages,
leaves existing data and successful transfer counters intact and reports
the error. Under its provider gate, SimpleFS also calls
`BlockDevice::prepare_write(first_block, bytes)` before overwriting any
sector of a replacement extent. The default implementation needs no
reservation. This does not make device I/O failures transactional.

## Native PCI attachment

Use `ok/driver/pci.hpp` for hardware. The built-in `PciBusDriver` and
`OkDriverRegistry` remain separate diagnostic models. All new module calls
are free functions in `ok`. They return `Status` or `Result<T>`. PCI
management is serialized across CPUs. Contention returns `busy`, including
reentry from an IRQ callback. Run attach, reset and detach in task context.

### Inventory and configuration

Walk `native_module_pci_device(index)` from zero until `not_found`. Each
`PciDevice` gives vendor, device, a 24-bit class/subclass/interface code,
revision, header type and `address`. Name functions by segment, bus, slot
and function. The aggregate order is `{slot, function, bus, segment}`, so
`{slot, function}` still selects segment zero, bus zero. The inventory
holds 256 functions. A capacity error stops discovery. An all-ones ID or
a changed identity retires the entry with `no_device`. Skip that index
and release any resources. There is no insertion or replacement scan.

`arch::pci_config_read`, `pci_config_write` and `pci_config_update` take
aligned dword offsets and CPU-order values. Invalid reads return all ones.
Configuration mechanism 1 and the Malta and e500 pairs accept offsets below
256. ECAM accepts offsets below 4096. The kernel holds the `pci_config`
lock over each complete operation. At offset 4 an update preserves latched
status unless explicitly set. Legacy writes and updates are ignored on
managed bridges and claimed functions. Use the operations below to
control decoding, DMA and interrupts on a claim. Keep using the serialized
read for class-specific configuration. `native_module_pci_capability`
takes the address, ID and optional extended-list flag. It bounds and
checks links, with at most 48 conventional or 960 extended headers.

| Profiles | Configuration and memory | Interrupts |
| --- | --- | --- |
| i386, x86_64 | ACPI MCFG when present, otherwise mechanism 1. Two 32 MiB direct windows, plus the upper PCI hole through the x86_64 mapping window | Firmware INTx line and ISA overrides where available. Local APIC messages on vectors 64 through 95 when enabled |
| aarch64, arm32 | QEMU virt FDT ECAM, bus range and translated memory ranges | FDT interrupt map, GICv2m when the host names a frame |
| rv64, rv32 | QEMU virt FDT ECAM and translated memory ranges | FDT interrupt map to the PLIC |
| loongarch64 | Virt ECAM and the driver window at 0x50000000 | PCH-PIC INTx and PCH-MSI through EIOINTC on CPU 0 |
| mips, mips64 | GT-64120 pair, Malta memory window at 0x10000000 | PIIX4 to the 8259 pair |
| ppc | e500 pair, outbound window at 0xc0000000 | MPIC INTx |

The GT-64120 takes a little-endian selector and converts downstream data.
On big-endian Malta only the host bridge data at bus 0, slot 0 needs a
software swap. On Arm the high ECAM is accessible through a supervisor
aperture on aarch64 and a temporary LPAE translation on arm32. Both FDT
range widths are parsed. A 32-bit profile places memory BARs in reachable
low space, including BARs that support 64-bit addressing.

Boot walks multifunction slots and bridge subtrees, then checks remaining
buses in each host range. Valid sibling bus ranges are reserved before
numbering other bridges. Provisional subordinate limits shrink after
discovery. The kernel sizes endpoint BARs with decoding and bus mastering
off, reserves aligned nonconflicting firmware placements inside supported
ranges first and allocates the rest. It programs I/O, memory and
prefetchable bridge windows including upper registers. Only prefetchable
memory can cross a type-1 bridge above 4 GiB. A bridge can forward DMA
while its endpoints still have bus mastering off.

### Ownership and DMA

1. Pass the original `NativeModuleContext` and address to
   `native_module_pci_claim`. The slot and generation own the whole
   function. The kernel programs both halves of wide BARs, verifies
   readback and enables decoding with INTx masked and mastering off.
   A failed rollback retains the claim for cleanup.
2. Query `native_module_pci_bar` with index 0 through 5. `PciBar` reports
   the PCI address, translated CPU physical address, byte size and I/O,
   width and prefetch flags. The high half has no independent resource.
   `native_module_pci_map` takes the same index, byte offset, length and
   optional attribute. It maps a contained memory subrange, uncached by
   default. Write combining requires a prefetchable BAR. The returned
   `KernelMapping` reports the actual attribute. Use
   `native_module_pci_unmap` with that handle. Generic
   `native_module_ioremap` denies pages intersecting PCI memory ranges,
   BARs or ECAM. Legacy `pci_driver_slot` hints confer no ownership.
3. `native_module_pci_allocate_coherent` takes size and inclusive address
   mask. Pair it with `native_module_pci_free_coherent`. These allocations
   belong to the claim. The frame search wraps its hint and considers only
   runs whose requested bytes fit the mask before charging the owner.
   DMA bus addresses equal CPU physical RAM addresses. There is no IOMMU
   or bounce buffer. For streaming DMA use the existing
   [direction-specific map, sync and unmap calls](module-services.md).
   The driver owns streaming buffers and must stop transfers and return
   them to the CPU before freeing them. Malta uses cache maintenance on
   streaming buffers and the uncached alias for coherent allocations.
4. Use `native_module_pci_master` to enable bus mastering only after the
   queues and completions are ready. Stop submissions and remove vectors
   before `native_module_pci_reset`. PCIe FLR disables mastering, waits
   up to 100 ms for pending transactions, issues the reset, waits 100 ms
   and programs the claimed BARs again. Reinitialize the device and
   explicitly enable mastering again. Unsupported FLR returns `unsupported`.

### Interrupts and retirement

`native_module_pci_intx` walks toward the root, rotating the pin by the
downstream slot at each bridge. It resolves the resulting root pin
through the firmware map or board wiring. `interrupt::pci_intx_line`
remains the bus-zero helper.

After platform IRQ startup call `native_module_pci_irq` with context,
address, `PciInterrupt` kind, index, logical CPU, handler and data. The
result is a platform line usable with `wait_for_line`. Use index zero for
`intx` or single-message `msi`, and the table entry number for `msix`.
Allocate MSI-X entries independently. The table must fit its assigned BAR.
Each message owns one exclusive line. INTx allows four handlers on a line,
which share the route and must each check their own device status. All
handlers run through the deferred router with the existing delivery and
service counters. No module callback runs in the trap.

Use `native_module_pci_mask`, `native_module_pci_route` and
`native_module_pci_free_irq` with the same index. Masking changes the
source on that function. A single-message MSI uses its enable bit.
For shared INTx a route change affects the line. Select one interrupt
mode per function. If messages are unavailable, try INTx. The current
Arm and RISC-V controller backends are GICv2 and PLIC. There is no
GICv3 ITS or IMSIC trap and routing backend on these profiles.

Stop producers and device queues before `native_module_pci_release`,
exit or the shutdown stop callback. The kernel masks sources, disables
mastering, checks pending PCIe transactions, removes handlers and waits
out snapshots, unmaps MSI-X and driver mappings, returns claim-owned
coherent runs and restores BARs with mastering off. On removal it skips
further device access and retires software resources. The service holds
128 mapping, 128 vector and 128 coherent buffer records across owners,
subject to controller and module memory limits. A busy teardown retains
the remaining resources. Failed init and successful exit invoke cleanup
before the loader checks for residual handlers and memory. An unsafe
unload retains the image. Shutdown restores bridge registers from the
leaves upward after module stop.

The LoongArch rescue keyboard and mouse retain their separate bus-zero
probe. Their slot range at 0x40000000 is also reserved against generic
MMIO mapping. They verify decode-off, BAR programming and rollback before queue
publication. A failed rollback retains the slot for shutdown. Their live
mastering functions cannot be acquired through a module claim.

### SDK changes in this worktree

The module ABI number is unchanged. Rebuild all users of the headers.
No `BlockDevice` or module descriptor layout changes here.

- `arch::PciFunction` appends `u8 bus` and `u16 segment`. The existing
  three `arch::pci_config_*` exports take this changed value by copy.
  Their linkage names are unchanged. `pci_config_available()` is true
  for all ten builds, with actual presence determined at boot.
- New `PciDevice` fields in order are `address`, `u16 vendor, device`,
  `u32 class_code`, `u8 revision, header`. New `PciBar` fields are
  `u64 bus, physical, size`, then `bool io, wide, prefetch`.
  `PciInterrupt` has underlying type `u8` and values 0, 1, 2 in the
  order INTx, MSI, MSI-X. `KernelMapping`, `DmaCoherentBuffer`,
  `NativeModuleContext` and `PlatformLine` keep their layouts.
- The complete set of new exports has prefix `ok::native_module_pci_`
  and suffixes `device`, `capability`, `intx`, `claim`, `release`, `bar`,
  `map`, `unmap`, `allocate_coherent`, `free_coherent`, `master`, `reset`,
  `irq`, `mask`, `route`, `free_irq`. No export was removed.
- Other header changes include the `pci_message` lock rank 95, the
  router's per-line exclusive flag and per-handler PCI generation.
  `IrqRouter::bind` accepts exclusivity and generation. `handlers_within`
  and `platform_irq_handlers_within` accept the generation entering exit.
  There is a defaulted maximum start address in `FrameAllocator::allocate_contiguous`
  and `ModuleMemory::allocate_pages`. These methods are internal to
  the kernel and add no module imports.

`scripts/test_pci_config.py` exercises synthetic registers, device trees,
interrupt snapshots and removal. The debug boot marker
`OK_PCI config=virtio-blk bar=assigned master=off` records a temporary
claim, configuration readback and restoration of the QEMU test disk.
It does not establish device DMA, interrupt delivery or OS driver behavior.

## Driver ABI

`include/ok/driver/abi.hpp` defines the driver interfaces used by the
roadmap tests. It includes:

- `OkDriverManifest`, `OkDevice`, `OkDeviceId`, bus type, device class, and
  resource descriptors;
- `OkDriverModule` lifecycle hooks: `match`, `probe`, `attach`, `start`,
  `suspend`, `resume`, `remove`, and `shutdown`;
- `OkProbeContext` for device, MMIO, IRQ, resource manager, DMA mapper, and
  work queue access;
- runtime primitives for MMIO words, I/O ports, DMA buffers/mappings, work
  queues, timers, refcounts, mutexes, wait queues, slab allocations, and
  bounded kernel-thread records;
- native operation interfaces for block, network, input, and display devices.

ObfuscationOS owns Linux driver adaptation. The fake PCI driver in
`tests/kernel/roadmap` is a fixture.

This registry is an in-kernel, fixed-capacity model. Loadable drivers use
the [native module loader](native-module-loader.md) and the PCI service above.

The experimental [liblinux supervisor](liblinux.md) owns a separate early
lease on one dedicated x86_64 Virtio block function when explicitly enabled.
The MIT C fixture tests a read-only split queue before native probe.
A second fixture uses a dedicated network function on x86_64 or a modern
virtio-mmio transport on aarch64. It runs as a scheduled domain after
platform IRQ startup. The Linux-facing runtime belongs in the separate
liblinux repository.

After boot creates the scheduler idle process, `DriverManager` registers every
built-in driver as a background kernel daemon process named
`drv:<driver-name>`. The driver logic still runs in kernel space, but `ps aux`
can show the specific driver daemon that owns each scheduler process slot when
the shell is running as `kernel`.

Block storage uses `BlockDevice`, which reports geometry and performs aligned
sector reads/writes. `NullBlockDriver`, `RamBlockDriver`, and `VirtioBlockDriver`
implement that interface. ObfuscationOS supplies external disk and
USB transports.

## Tagged block I/O

`BlockDevice::block_queue()` defaults to null. Existing synchronous
devices and the single-outstanding [submission companion](ext4-storage.md#driver-and-sdk-boundary)
remain valid after recompilation. For concurrent I/O a driver
overrides this accessor to return a stable
`driver::BlockQueue*` for the same device. Implement the three methods
from `ok/driver/block_queue.hpp` as follows.

1. `BlockLimits limits() const` returns the stable usable depth, maximum
   bytes per request and FUA support. Count complete descriptor chains,
   including DMA and segment limits. Leave FUA false unless the transport
   really persists a write before reporting success.
2. `Result<u64> submit(BlockTransfer)` copies the descriptor and returns
   a tag unique among live requests. Translate `first_block` in device
   blocks (512 bytes for ext4). Use `out` for reads, `in` for writes and
   neither for flush. Reserve an independent header, DMA mapping or bounce
   buffer, status byte and chain per request. Publish its head and kick
   without waiting. A refusal, including a full queue, borrows nothing.
   Drain predecessors before a flush or FUA write and exclude successors
   through its completion. Coordinate synchronous methods with the same ring.
3. `Result<bool> poll_tag(u64)` reaps used heads in any order. Associate
   each head with its live tag and retain other results for their pollers.
   Finish read copies and release DMA ownership before returning true or
   an error. Return false while pending. Permit another CPU to poll, hold
   no CPU lock across calls and provide polling progress without IRQs or
   another scheduler turn. On timeout fence DMA before retiring affected
   tags. A reset must account for every outstanding chain and exclude late
   completions from the old ring.

### Shared slots

Two mounted volumes can share a queue or a request gate: namespaces of one
NVMe controller, partitions of one disk, ports behind one AHCI gate or USB
disks behind one xHCI controller. `submit` and the synchronous methods may
answer `busy` or `would_block` in that case, also to a volume with no request
of its own. The answer promises that the reason goes away without the caller.
A removed, failed or stopped device must return another error, since the
filesystems repeat a refused request until it is taken.

A completed request keeps its slot until it is polled. A parked ext4
checkpoint might have to wait for its owner to run, which on one CPU cannot
happen while another volume waits. The waiter therefore polls the parked
submissions of the other mounts (`ok/block/contention.hpp`). It only tries
their gates, so two waiting volumes cannot block each other. A volume with no
request in flight owns no slot and takes no lock that reclaim needs.

[Block sessions](block-sessions.md#tagged-transfers), SimpleFS, the sector
cache and ext4 recovery also wait per refused request. This includes a
SimpleFS device reservation before an extent write. The sector cache
releases its lock before helping a parked peer and checks the attachment
and cache entries again on return. Recovery rechecks the device geometry
before retrying a read, write or flush.

Captured ext4 calls park while they wait. FAT, ISO 9660 and synchronous ext4
steps poll under their provider gate and serve interrupts, as they do for
their own requests. While anyone waits, a volume makes a short pause before
its next batch, so that a barrier can find the queue empty. Without a waiter
this costs one load per batch.

Stop new clients, let the filesystem drain and flush, then retire remaining
tags before releasing the ring or device. Keep the queue alive for the
device registration and mount lifetime.

## Display And GUI

The display stack has three layers:

- `FramebufferDisplayDriver` is the portable logical display device used by the
  kernel and tests. It stores a 480x270 RGBA framebuffer, boot text, and a stable
  checksum. GUI presents enter through a frame-level driver API, so the
  compositor stays independent from the physical display backend. Backends such
  as ramfb ask the GUI module for per-CPU render workers while still receiving
  one logical frame through this driver API.
- `ok::gui::GuiCompositor` is the restartable GUI module above the framebuffer.
  It owns fixed-capacity surfaces, rectangle/pixel/text drawing, and composition.
  It renders a short startup animation during boot and tracks normal,
  minimized, maximized, and focused surface state. Minimized surfaces are
  exposed through the bottom taskbar, while maximized surfaces leave the taskbar
  visible. Fixed taskbar launchers open another `oksh` or another `fm`. It also
  consumes platform mouse events for title-bar dragging,
  bottom-right resizing, and window control buttons. Keyboard input is routed to
  the focused surface.
  The debug shell renders command history and active input to a
  resizable `oksh` GUI surface while keeping serial output unchanged, and the
  `fm`/`fileman` command opens a separate GUI file-manager surface for VFS
  directory listings and mouse navigation.
- `RamFbConsole` is the QEMU-visible platform backend. It initializes `ramfb`
  through fw_cfg DMA, owns the 960x540 guest-RAM pixel surface, scales logical
  GUI frames through the display driver's platform present hook, and redraws the
  hardware-facing pointer once at the end of each GUI frame.

QEMU tests attach a temporary `virtio-blk-pci` disk on every bootable target.
QEMU window tests attach `ramfb` on bootable architectures whose QEMU machine
exposes fw_cfg. The visible window is therefore a real pixel framebuffer rather
than a serial console or VGA text surface on `i386`, `x86_64`, `aarch64`,
`arm32`, `rv64`, `rv32`, and `loongarch64`. QEMU Malta and ppce500 do not expose
fw_cfg/standalone `ramfb`, so `mips`, `mips64`, and `ppc` use the serial VC
window fallback. The ramfb console uses spaced bitmap glyph rendering for legacy
boot/debug output, then lets GUI presents take over the full visible framebuffer.

The PCI model cannot establish virtqueue completion, scanout or disk DMA.
Check those paths with the actual driver.

On `aarch64`, `arm32`, `rv64`, and `rv32`, graphical keyboard and mouse input is
delivered through QEMU virtio-mmio input devices. The platform code supports the
legacy virtio-mmio queue registers used by QEMU `virt` here, maps Linux input
key codes into shell characters, forwards scaled logical mouse-relative events
into the GUI compositor, and then moves a small framebuffer pointer. UART input
remains as a fallback for headless serial use. F12 creates a fresh GUI shell
window, F1 opens a fresh GUI file manager, and Ctrl-letter combinations map to
the conventional control characters used by the shell, including Ctrl-C.

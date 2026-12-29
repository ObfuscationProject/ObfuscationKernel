# Drivers

Drivers derive from `ok::driver::Driver` and are managed by `DriverManager`.
Driver registration is constrained by the `KernelDriver` concept.

Built-in drivers:

- `ConsoleDriver`: appends output to an in-memory console buffer.
- `TimerDriver`: counts timer ticks.
- `NullBlockDriver`: accepts writes and returns zero-filled reads.
- `RamBlockDriver`: exposes a writable fixed-size RAM disk through the generic
  `BlockDevice` sector API for SimpleFS and future block-stack tests.
- `VirtioBlockDriver`: binds an emulated virtio block PCI device and exposes it
  through the same `BlockDevice` sector API. QEMU tests attach a temporary
  virtio-blk disk image so filesystem tests run against the virtual-disk path.
- `FramebufferDisplayDriver`: exposes a simple 32-bit RGBA framebuffer with
  clear, pixel, rectangle, GUI-frame present, GUI-pixel fallback, text-line, and
  checksum operations. Kernel boot writes
  Linux-style startup lines through this driver so `qemu-window-test` can show
  the same debug output that the QEMU checker validates. The GUI compositor also
  targets this logical framebuffer before the driver delegates frame presentation
  to platform code such as ramfb. The backend tag can be `memory_framebuffer`,
  `vga_text`, `ramfb`, or `virtio_gpu_pci`, and the driver reports whether GUI
  frame composition should use CPU-side render worker threads.
- `VirtioGpuPciDisplayDriver`: binds the emulated PCI display device and
  presents the kernel framebuffer through the virtio-gpu-pci path used by QEMU
  window tests.
- `KeyboardDriver`: decodes PS/2 set-1 scancodes into key events and ASCII
  characters in polling or interrupt mode.
- `Ps2MouseDriver`: queues PS/2 mouse packets for pointer/button input.
- `ok/arch/pci_config.hpp`: the only way to the PCI configuration registers of
  bus 0, for the kernel and for native modules (`pci_config_read`,
  `pci_config_write`, `pci_config_update`). The PC, Malta and e500 boards have
  one address and data register pair for all CPUs, so the kernel serializes
  every access (lock rank `pci_config`). `scripts/test_pci_config.py` refuses
  another user of the pair in the kernel's sources. On big-endian Malta
  the GT-64120 takes a little-endian selector. It converts downstream data
  itself, so the kernel swaps data only for the bridge at bus 0, slot 0,
  on both reads and writes. The LoongArch rescue keyboard and mouse use
  the same service for discovery, BAR setup, command, capabilities and INTx
  pin reads. Only the service maps ECAM. The driver accesses the Virtio
  registers in the assigned BARs directly.
- `PciBusDriver`: records PCIe configuration-space style device identities and
  exposes enumeration to the kernel. The initial model publishes an emulated
  xHCI controller so bus/device probing is testable before real MMIO access is
  added.
- `UsbXhciControllerDriver`: owns the USB controller layer and exposes attached
  USB device descriptors.
- `UsbHidKeyboardDriver`: translates USB HID keyboard reports into kernel key
  events and ASCII input.
- `UsbHidMouseDriver`: translates USB HID mouse reports into pointer packets.

Driver I/O mode is represented by `IoMode` with polling, interrupt, and DMA
variants. The current x86 boot image uses polling for the early keyboard path;
the mode field is already part of `KernelConfig` so interrupt-backed drivers can
be enabled without changing the generic kernel entry.

## PCI attachment

The kernel serializes each bus 0 configuration operation, including a masked
read-modify-write. The caller owns exclusion across a whole attachment.
Use aligned dword offsets below 256 and CPU-order values. At offset 4,
`pci_config_update` clears the status half of the value before applying
the masks. Keep status bits zero in command writes to preserve latched events.

`pci_driver_slot` supplies a candidate one-MiB bus window, or zero if none
exists. The PC profiles also offer a spare. The address grants no ownership
and proves no BAR size. Distribution drivers must check foreign decoders
without writing them. For a nonzero firmware BAR, its alignment bounds its
possible extent even when it starts in its own slot. Only a known placement
whose size was checked can rely on the slot limit.

The LoongArch rescue input probe saves the command and BAR0, BAR1, BAR4
and BAR5. It skips unreadable commands and unsupported BAR types.
It checks that decoding and bus mastering are off before BAR
writes, then verifies BAR1 and both halves of BAR4 with the saved
attributes, and checks the final command before MMIO. On failed placement,
capability, kind or queue setup it verifies rollback, restoring the
command only after confirming any changed BARs. These failures precede
queue publication. A failed rollback retains the slot and saved values
for retry at shutdown. Other probes skip claimed slots.

Distribution drivers own rollback across discovery and attachment. The
kernel PCI service has no saved configuration to restore if a later
initialization step fails. Restoring a command that enables DMA requires
a quiescent device. If a halt cannot be confirmed, keep bus mastering disabled.

## Driver ABI

`include/ok/driver/abi.hpp` defines the current native driver ABI used by
roadmap tests and future loadable driver work. It includes:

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

Linux driver adaptation is owned by ObfuscationOS under `compat/linux`. The
existing PCI shim and its tests live there as a behavior model, consuming the
exported native Kernel SDK. The native fake PCI driver is a test fixture under
`tests/kernel/roadmap`, not part of the public driver interface.

The ABI is still in-kernel and fixed-capacity. It is stable enough for 0.1.x
driver bring-up tests, but external driver loading, relocation, signing,
hotplug, real MSI/MSI-X routing, and full DMA isolation are future work.

After boot creates the scheduler idle process, `DriverManager` registers every
built-in driver as a background kernel daemon process named
`drv:<driver-name>`. The driver logic still runs in kernel space, but `ps aux`
can show the specific driver daemon that owns each scheduler process slot when
the shell is running as `kernel`.

Block storage uses `BlockDevice`, which reports geometry and performs aligned
sector reads/writes. `NullBlockDriver`, `RamBlockDriver`, and `VirtioBlockDriver`
implement that interface today; ATA, NVMe, USB mass storage, and full
virtio-blk virtqueue transport can share it later.

The PCIe/USB driver plan keeps discovery separate from transport:

- PCIe root/bus drivers own enumeration, BAR metadata, class/subclass/prog-if
  matching, and interrupt routing policy.
- Device drivers bind by stable IDs and class codes through `DriverManager`.
- USB host controller drivers expose controller-independent device, endpoint,
  keyboard, and mouse report objects.
- Real xHCI MMIO rings, MSI/MSI-X, DMA mapping, and hotplug handling are future
  transport implementations behind the existing driver interfaces.

## Tagged block I/O

`BlockDevice::block_queue()` defaults to null. Existing synchronous
devices and the single-outstanding [submission companion](ext4-storage.md#driver-and-sdk-boundary)
remain valid after recompilation. For concurrent I/O the ObfuscationOS
virtio-blk device overrides this accessor to return a stable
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

The current driver model still validates virtio-gpu enumeration through the
internal PCI model; BAR mapping, virtqueues, EDID, scanout resource management,
and true disk DMA are the next implementation steps.

On `aarch64`, `arm32`, `rv64`, and `rv32`, graphical keyboard and mouse input is
delivered through QEMU virtio-mmio input devices. The platform code supports the
legacy virtio-mmio queue registers used by QEMU `virt` here, maps Linux input
key codes into shell characters, forwards scaled logical mouse-relative events
into the GUI compositor, and then moves a small framebuffer pointer. UART input
remains as a fallback for headless serial use. F12 creates a fresh GUI shell
window, F1 opens a fresh GUI file manager, and Ctrl-letter combinations map to
the conventional control characters used by the shell, including Ctrl-C.

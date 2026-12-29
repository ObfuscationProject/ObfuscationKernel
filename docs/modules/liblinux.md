# Early liblinux driver domain

This is an opt-in kernel experiment after alpha 2. The default kernel has
no domain boot hook, driver image or reserved domain pool. With
`--liblinux=y`, the boot CPU calls `ok::domain::boot` once after memory
discovery, outside the kernel lock, before native device, AP, scheduler
or userland startup. The worker and its leases end before normal boot
continues. A refused package leaves normal boot available. There is no
live domain at system shutdown.

Only x86_64 implements entry. The same option on i386, aarch64, arm32,
rv64, rv32, loongarch64, mips, mips64 and ppc compiles the common code
and reports an unsupported architecture before claiming anything.
[Qualification](../qualification/LIBLINUX.md) separates hosted checks,
guest gates and work still needed.

## Ownership and licensing

The kernel supervisor under `src/domain/` and the x86_64 backend remain
under the kernel's GPL-3.0 licence. Only the new C headers in
[`include/liblinux/`](../../include/liblinux/LICENSE) and the independent
test driver and linker script in `tests/fixtures/liblinux/` use MIT.
Keep the MIT notice with copies of the headers and fixture. No Linux
implementation, kernel C++ object, native module service or runtime library
is linked into the driver. The hardware protocol follows the public
[Virtio 1.2 specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html),
sections 2.4, 2.7, 4.1 and 5.2.

Linux-facing headers and implementation belong in the separate MIT
liblinux repository. ObfuscationOS owns package selection, proxy and
distribution policy. Its existing compatibility models provide no
runtime here. See the [first network driver inventory](liblinux-virtio-net.md).
Audit the licences of the actual combination before distribution.

## Admission

`tools/build_domain.py` builds just the fixed in-tree fixture using the
selected x86_64 GCC and linker. The owner opts into trusting that build
by enabling the option. Its immutable native data contains a single
approved pair of SHA-256 digests, one for the complete ELF and one for the
manifest. A running worker cannot supply or alter the policy. Changing
the trusted build changes the approved pair. There is no external package
or key installation path yet. Absent policy and the reserved signed mode
both refuse admission. Signed mode cannot fall back to exact hashes.

On each start the supervisor captures at most 16 KiB of ELF and exactly
64 bytes of manifest, hashes both copies and validates only those bytes.
The manifest is sixteen little-endian 32-bit words in this order.

| Words | Required values |
| --- | --- |
| 0–3 | Magic, exchange major and minor, ELF machine |
| 4–7 | Page size, split block feature, bus-zero slot, PCI vendor/device word |
| 8–11 | Arena pages, queue size, nanoseconds per nominal tick, ring slots |
| 12–15 | Maximum code pages, worker count, two zeros |

The accepted ELF64 little-endian `ET_DYN` subset has one page-aligned
RX load at file and virtual offset 4096, at most two pages, with the
entry in file-backed text. The three section headers describe the null
section, that same text and the section-name strings. There is no
interpreter, dynamic table, import, relocation, writable segment or BSS.
The loader copies code to private backing. It never enters an arbitrary
Linux module or uses the native module loader.

## MIT exchange 1.0

The SDK's existing header export includes the following new layouts.
No existing native or UAPI layout, module ABI number or exported native
module symbol changes. The independent exchange version applies only to
these fixed-width little-endian records.

| Header | C type | Bytes | Contents |
| --- | --- | ---: | --- |
| `liblinux/exchange.h` | `ll_header` | 64 | Version, total size, target, features, generation, lease and limits |
| | `ll_message` | 64 | Record size, operation, result, generation, sequence, handle, arguments and reserved fields |
| | `ll_ring` | 264 | Two 32-bit indices and four messages |
| | `ll_exchange` | 856 | Header followed by commands, replies and events |
| `liblinux/split_block.h` | `ll_descriptor` | 16 | Device address, length, flags and next index |
| | `ll_used` | 8 | Completed head and written length |
| | `ll_block_page` | 4096 | Proposed chain, queue indices, request, sector and status |

The worker starts at the admitted entry with a fresh stack. Constants
in the headers specify virtual addresses within this profile. No native
pointer, callback, lock or kernel structure crosses the exchange.
`LL_HELLO` confirms the supervisor's exact header. A peer can accept a
new minor with unchanged geometry and supported requirements. Both
record sizes, major, magic, target, required features, page size, clock
unit, capacity, generation and reserved fields are checked. Each call
has one sequence, also its request ID. The handle class is fixed by the
operation. A generation has at most 128 calls, so IDs cannot wrap.

Each ring has one producer and one consumer. Compute distance modulo
2³², reject distances over four and mask the slot index by three. Release
publishes a filled slot or returns its space. Acquire precedes copying or
reuse. A message is a private snapshot after dequeue. The worker submits
one command then executes `int $0x81`. The trap reserves reply space
before acting. A malformed request ends the generation. A full event
ring retains pending IRQ and timer state. The supervisor rechecks events
with interrupts disabled before parking, and rechecks on every physical
wake. The single worker cannot run concurrently with native dispatch.
The synchronous stop call needs no event space or reply.

| Operations | Rights and limits |
| --- | --- |
| `LL_ALLOC`, `LL_FREE` | One zeroed page per allocation, at most four. Exhaustion returns `LL_NO_MEMORY`. Free requires the current token and exact offset. |
| `LL_PCI_READ` | Only aligned ID and class/revision words on the bound function. |
| `LL_MMIO_READ`, `LL_MMIO_WRITE` | Typed common-configuration registers for the feature, status and queue-zero handshake. No raw BAR mapping, command writes or port I/O. |
| `LL_DMA`, `LL_BIND_QUEUE`, `LL_NOTIFY` | One coherent page, one private eight-entry hardware queue and one outstanding sector-zero read. |
| `LL_ARM`, `LL_WAIT` | One relative timer of 1–50 PIT ticks. Return to the saved worker when an event is available. |
| `LL_TIMER`, `LL_IRQ`, `LL_IRQ_ACK` | Sequenced events carry the timer or device handle and elapsed ticks. Only the live subscription and IRQ sequence may unmask the line. |
| `LL_STOP`, `LL_ABORT` | Stop after freeing scratch pages and draining events and I/O, or abandon without further callbacks. |

## Execution and memory

One non-migrating service thread has its own registers, 16 KiB guarded
stack, CR3 and native scheduler continuation. The supervisor switches
only from the boot path, outside native RCU readers. Native RCU records
a quiescent interval for each slice and resumes on return. The private
IDT, GDT and TSS select a trusted IST stack for calls, faults and IRQs,
and a separate emergency stack for catastrophic traps. The shared entry
page restores native CR3 before native dispatch. The assembly preserves
integer state, flags, FS/GS bases, x87 and SSE state. Entry refuses
OSXSAVE. Parked workers resume from the saved frame. A timer can discard
a spinning worker without returning to it or interrupting a native
operation halfway through.

The domain's fixed 14-page charge (56 KiB) covers two text pages, one
metadata page, one exchange page, four arena pages, two DMA/queue pages
and four stack pages. Supervisor tables, trap stacks, register saves and
the bounded admission capture are separate fixed native overhead. The
private root maps text RX, data NX, allocated arena pages only, the
granted DMA page during CPU ownership and the minimal transition pages.
Page tables, native stacks, the real submission queue, ungranted RAM and
the MMIO window have no private mapping. The supervisor splits affected
boot identity leaves and removes writable aliases before entry. It flushes
global translations by toggling PGE and uses flushing CR3 loads on each
switch. Only the boot CPU can have cached these translations. The
synchronous retirement flush precedes zeroing and reuse.

## Device and failure handling

The opt-in owner reserves the single-function modern Virtio block device
at `00:06.0` through the first native probe. The supported PC setup has
one dedicated level INTx line (9–11), no enabled MSI/MSI-X and a 16 KiB
64-bit BAR4 with the QEMU common, ISR and notify regions. The supervisor
checks the capability chain, other functions and interrupt assignments.
It uses the kernel's serialized PCI service and borrows the PIC before
the platform router starts. No runtime rebind is possible. If firmware
left this dedicated function mastering, reset it before sizing. Keep
mastering off after that handoff. Save and restore both BAR halves with
decode disabled. Map only the existing placement uncached in the native
root. Discard old controller state before returning the route.

The driver negotiates version 1 and read-only media, builds a split
chain and proposes it by token. The supervisor checks every address,
length, direction and link as well as the zero read header. It copies
the approved descriptors into the pinned hardware queue, publishes the
available index before the kick and withholds the DMA mapping during I/O.
An IRQ masks the line before EOI. The supervisor reads the device ISR,
acquires the used index, checks the head, length and status, and publishes
a pending event. It rechecks the ISR after a matching worker acknowledgement.

The watchdog counts two ticks without a service call while running, two
ticks for a masked IRQ, 50 for an outstanding read and 200 overall.
A clean stop, crash, bad free or timeout closes entry and timers first.
The supervisor masks the line, resets the device, verifies zero status
and disables bus mastering. Only then can the CPU mappings retire and
the charge return to zero. A boot has one initial attempt and at most
three fresh starts. The last retirement leaves the disk unbound for
normal native discovery. No fallback driver is installed by this probe.

Ring zero and identity DMA require trusted code and hardware. Driver
access through the exchange is constrained, but privileged code could
mask the timer, replace translations or issue port instructions directly.
There is no IOMMU or independent watchdog here. If confinement is proved
but reset fails, the model retains the sole reservation and refuses
restart. This x86_64 backend never asserts confinement. Unproved DMA
cessation after mastering, a failed CPU revocation or untrustworthy
transition state requires machine fail-stop under the design's third
recovery class. A CPU spinning with physical interrupts disabled may
never reach the supervisor.

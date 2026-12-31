# liblinux driver domain

Experimental and disabled by default.
Without `--liblinux=y` the kernel builds no domain supervisor, private
entry, embedded fixture or reserved pool. The option enables two paths.

* The x86_64 boot CPU runs a read-only block probe before normal driver
  and AP admission. Its reservations end before boot continues.
* After secondary bring-up, x86_64 and aarch64 start the platform IRQ
  service and schedule a persistent network task on CPU 0. It runs
  alongside the normal network poller and userland. A refused fixture
  leaves normal boot available. An already configured link takes priority.

The other eight profiles (i386, arm32, rv64, rv32, loongarch64, mips,
mips64 and ppc) report an unsupported architecture before claiming a
device. [Qualification](../qualification/LIBLINUX.md) separates hosted
models, guest checks and external integration.

## Ownership and licensing

The kernel supervisor under `src/domain/` and both architecture backends remain
under the kernel's GPL-3.0 licence. Only the new C headers in
[`include/liblinux/`](../../include/liblinux/LICENSE) and the independent
test drivers and linker script in `tests/fixtures/liblinux/` use MIT.
Keep the MIT notice with copies of the headers and fixture. No Linux
implementation, kernel C++ object, native module service or runtime library
is linked into the driver. The hardware protocol follows the public
[Virtio 1.2 specification](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html),
sections 2.4, 2.7, 4.1, 4.2, 5.1 and 5.2.

Linux-facing headers and implementation belong in the separate MIT
liblinux repository. ObfuscationOS owns package selection and
distribution policy. Its existing compatibility models provide no
runtime here. See the [first network driver inventory](liblinux-virtio-net.md).
Audit the licences of the actual combination before distribution.

## Admission

`tools/build_domain.py` builds the in-tree fixtures with the selected
target GCC and linker. The owner opts into trusting that build
by enabling the option. Each fixture has its own immutable
approved pair of SHA-256 digests, one for the complete ELF and one for the
manifest. A running worker cannot supply or alter the policy. Changing
the trusted build changes the approved pair. Absent policy and the
reserved signed mode both refuse admission. Signed mode cannot fall back
to exact hashes.

`--liblinux_driver=FILE` embeds a virtio network driver image or a whole
package from outside in the same way, for example one from the
[liblinux repository](https://github.com/ObfuscationProject/liblinux).
A debug kernel still gives the fixture the first two generations, for
the spin and guard trials, and then starts the driver. A package for a
PCI card starts at once. The option is for
qualification: a kernel that contains a driver is a combined work, and
its licence must permit that.

### Driver packages

A driver normally stays a file of its own, with its own licence. A
package is the 64-byte manifest, for a PCI driver its matches, and the ELF. At boot a kernel with
the domain looks for `/lib/modules/linux-net.okdrv` in the boot archive,
before the distribution's own drivers look for a card and before a disk
covers the archive. `Kernel::load_external_kernel_module` recognises a
package by the manifest's magic. It copies the file into frames, takes
the SHA-256 digests of both parts and starts the worker. The copy stays
for the whole boot: a restart admits only the same bytes. The call
waits up to two seconds, for a PCI card ten, until the driver has the link. If the driver
does not take the card, the worker is stopped, the copy is freed and the
distribution's driver can use it.

There are two places, one for a network driver and one for a graphics
driver, and the manifest's service bits choose. Each place has its own
task, trap stack, page tables, heap, generations and PCI ownership, so the
end of one driver leaves the other alone. Both share CPU 0, one slice at a
time. The graphics place looks for `/lib/modules/linux-gpu.okdrv`; its
service is not there yet and such a package is refused.

The digest check protects a restart, not the first load. Whoever can
write the boot archive or make the kernel load a module can already run
code in the kernel, so a package is trusted like a native module.
Neither user personality can load one. Signatures are planned for both
kinds of file.

`OK_LIBLINUX package=loaded` or `package=refused reason=...` reports the
outcome. A kernel with a distribution runs no built-in fixture, unless it
was built with `--liblinux_driver`.

On each start the supervisor captures the ELF, at most 16 KiB for block,
260 KiB for a virtio network driver and 1028 KiB for a PCI driver, and
the manifest. It hashes both copies and validates only those bytes.
The manifest is sixteen little-endian 32-bit words in this order. The
PCI profile below gives some of them another meaning.

| Words | Required values |
| --- | --- |
| 0–3 | Magic, exchange major and minor, ELF machine |
| 4–7 | Page size, profile, bus-zero slot and PCI ID (MMIO uses zero and device ID 1) |
| 8–11 | Arena pages, queue size, nanoseconds per nominal tick, ring slots |
| 12–15 | Maximum image pages, worker count, two zeros |

The block profile accepts an ELF64 little-endian `ET_DYN` file with one
page-aligned RX load at file and virtual offset 4096, at most two pages,
with the entry in file-backed text. The three section headers describe
the null section, that same text and the section-name strings.

The network profile accepts an ELF64 little-endian `ET_EXEC` file linked
with [`program.ld`](../../include/liblinux/program.ld) for
`LL_IMAGE_BASE`. It has exactly three loads: code (RX), constants (R) and
data (RW, with zeroed memory behind it). Each begins at the first free
page after the one before, and its file offset is its distance from the
base plus 4096. Together they take at most 64 pages. The entry lies in
the code. Section headers are ignored. The capture is the backing: the
loads are mapped from the bytes that were hashed, and everything after
the stored data is cleared first.

Neither profile has an interpreter, dynamic table, import or relocation.
The loader never enters an arbitrary Linux module or uses the native
module loader.

## Block profile, MIT exchange 1.0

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

## Block execution and memory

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
high direct-map leaves and removes writable aliases before entry. The
x86_64 worker has a separate high branch for the transition pages alone.
Queue addresses and PCI grants carry physical addresses. It flushes
global translations by toggling PGE and uses flushing CR3 loads on each
switch. Only the boot CPU can have cached these translations. The
synchronous retirement flush precedes zeroing and reuse.

## Block device and failure handling

The opt-in owner reserves the single-function modern Virtio block device
at `00:06.0` through the first native probe. The supported PC setup has
one dedicated level INTx line (9–11), no enabled MSI/MSI-X and a 16 KiB
64-bit BAR4 with the QEMU common, ISR and notify regions. The supervisor
checks the capability chain, other functions and interrupt assignments.
It uses the kernel's serialized PCI service and borrows the PIC and PIT before
the platform router starts. No runtime rebind is possible. If firmware
left this dedicated function mastering, reset it before sizing. Reset a
device whose status register still holds a firmware driver's bits. Keep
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

## Network profile, MIT exchange 1.3

The new SDK files are `include/liblinux/split_net.h` and
`include/liblinux/program.ld`. The existing
control records and block profile keep their layouts. No native, module
or UAPI layout or module symbol changes. The module ABI does not change.
The new operation numbers start at 32. Network manifests require
feature 2, machine 62 or 183 and 256 arena pages. These are a heap at
`LL_HEAP_BASE`, zeroed for every generation, which the driver divides
itself without calls. The exact pair policy is the same as for block.
Version 1.1 had no heap and only one load of code. Version 1.2 had no
room for a line of text. Admission requires the exact minor, so a driver
package must be built with the headers of the kernel that loads it.

| New C layout | Bytes | Contents |
| --- | ---: | --- |
| `ll_frame` | 1536 | Generation, sequence, length, reserved word, 1514 bytes and padding |
| `ll_frames` | 12296 | Two 32-bit indices and eight frames |
| `ll_net_stats` | 48 | TX and RX packet and byte counts, RX drops and TX busy returns |
| `ll_net_link` | 64 | Generation, six MAC bytes, carrier, reserved byte and statistics |
| `ll_net_queue` | 216 | Eight proposed descriptors, available heads, completed entries, indices and reserved word |
| `ll_net` | 25216 | Link, TX and RX rings, two queue mirrors and the driver's last line of text |
| `ll_net_buffer` | 1526 | Modern Virtio network header and one Ethernet frame |

A generation starts with a fresh stack and zero rings. `LL_SHARED_BASE`
still names the control exchange. `LL_NET_BASE` names the network
records. The 352-page reservation (1.4 MiB) covers 66 pages for the
captured image and its metadata, one control page, seven network pages,
two private hardware queues, sixteen page buffers, four worker stack
pages and the 256-page heap. A native task
record and 64 KiB supervisor stack, page tables and transition state
are fixed additional overhead. No native stack, hardware descriptor
table or BAR is mapped in the worker. Native kernel aliases and the
transition state are trusted. The worker root maps code RX, constants
read-only and everything else NX.
See [x86_64](../arch/x86_64.md) and [aarch64](../arch/aarch64.md).

| Call or event | Contract |
| --- | --- |
| `LL_HELLO`, `LL_NET_FEATURES_READ`, `LL_NET_NEGOTIATE` | Check the exact header and require modern Virtio, MAC and status. No packed queues, merged buffers or offloads. |
| `LL_DMA`, `LL_BIND_QUEUE` | Offset 0 selects RX, 1 selects TX. Grant eight coherent pages per direction once per generation. Return a distinct lease and base device address. Bind a private split queue using that lease. |
| `LL_NET_READY`, `LL_NET_CONFIG` | Complete device setup. Return the six MAC bytes in the low 48 bits and link up in bit 48 from a stable config generation. |
| `LL_NOTIFY` | Check the lease, modular distance, unique free heads, address, direction, length and TX header. Copy approved descriptors, withdraw worker mappings, release the available index and kick. |
| `LL_NET_POLL` | Acquire the used index, verify each head is outstanding and check the written length. Restore CPU access for completed pages and publish the mirror. |
| `LL_ARM`, `LL_WAIT` | Arm a one-shot for 1–50 nominal 10 ms ticks. Park with all RX buffers posted. The next event consumes the arm. The fixture uses one tick to bound lost-interrupt recovery. |
| `LL_IRQ`, `LL_IRQ_ACK`, `LL_TIMER`, `LL_NET_WAKE` | Acknowledge the sequenced IRQ before issuing more work. The timer or a queued TX copy can independently wake the worker. Recheck both queues on every wake. |
| `LL_SHUTDOWN`, `LL_STOP`, `LL_ABORT` | Orderly removal ends in a stop call. Abort or a physical fault goes straight to revocation. |

The fixture writes its split-ring proposals, filters RX headers, posts
complete frames and refills buffers. Neither endpoint overwrites a full
frame ring. Each index has a single writer, with release publication and
acquire observation. Reject distances above eight, wrong generation,
wrong sequence, reserved bits or lengths outside 14–1514. A full RX
ring drops and counts the new packet. The native TX adapter returns
`would_block` on loss of carrier or credit. It never waits for a worker
under the network stack lock. Hardware completion returns credit when
the native reaper consumes it. The network gate serializes worker
slices, copies and replacement. See [network service](network.md).

## PCI profile, MIT exchange 1.4

`include/liblinux/pci.h` lets a driver program one PCI function by
itself. The [design](../design/LIBLINUX_PCI.md) explains the choices.
Operation numbers start at 48. A package combines two independent bits:
`LL_PCI` is the device profile and `LL_ETHERNET` is a service, the same
frame rings, link record and statistics as above.

**The driver writes bus addresses into the device. There is no IOMMU, so
a wrong one can overwrite any memory.** Every start prints
`dma=unprotected`. Such a package needs the same trust as a native module.

| Manifest words | PCI meaning |
| --- | --- |
| 5 | `LL_PCI`, with or without `LL_ETHERNET` |
| 6 | Number of matches, 1–256. Each takes 16 bytes after the manifest: PCI ID, subsystem or all ones, class and class mask |
| 7 | `LL_PCI_RUN` |
| 8 | Heap pages, a multiple of 16 up to 2048 |
| 12 | `LL_PCI_IMAGE_PAGES` (256) |

The kernel gives the domain the first unclaimed function that matches and
claims it through its PCI service. A package without a function prints
`pci=absent` and leaves boot as it is. The digest of the manifest covers
the matches.

| Call or event | Contract |
| --- | --- |
| `LL_CLOCK` | Monotonic nanoseconds and the frequency of the CPU counter, which the driver may read itself. |
| `LL_PCI_BAR` | Bus address, size and kind of one BAR. |
| `LL_PCI_CONFIG` | Aligned read, or a filtered write. The header except cache line size and latency, the power, MSI and MSI-X registers, function level reset, address services and virtual functions belong to the kernel. A write that would change them answers `LL_DENIED` and the domain goes on. |
| `LL_PCI_MAP`, `LL_PCI_UNMAP` | Part of a memory BAR, uncached or, when prefetchable, write combining. Pages with the MSI-X table or its pending bits appear as read-only zeros. |
| `LL_PCI_COHERENT`, `LL_PCI_COHERENT_FREE` | Contiguous zeroed memory that ends below a bus address. |
| `LL_PCI_VECTORS` | MSI-X vectors, one MSI vector or the INTx line, in this order of preference among the kinds asked for. Zero returns them. |
| `LL_PCI_MASK`, `LL_PCI_MASTER`, `LL_PCI_RESET` | Mask a vector, switch bus mastering, reset the function. A reset needs the vectors returned first. |
| `LL_IRQ` | The event carries one bit for each vector. It needs no acknowledgement. An INTx line stays masked until `LL_PCI_MASK` opens it. |
| `LL_NET_WAKE` | A frame to send, or the ring of received frames was full at the last wait and is empty now. A driver leaves further frames in the card until then. |
| `LL_WAIT` | `value` counts the frames that the device has sent since the start, so the kernel can return their credit. |

The heap at `LL_PCI_HEAP_BASE` consists of runs of 64 KiB, each contiguous
for the device. `LL_PCI_RUNS_BASE` holds a read-only table with the bus
address of each run, so mapping a buffer for a transfer needs no call.
Coherent memory and registers lie in ranges of their own with a gap after
each piece. All of it is on x86_64 and aarch64 only, both with coherent
transfers.

A driver that offers Ethernet gets its link when it first waits with
`ll_net_link.generation` filled in, so a probe may sleep as long as it
needs before that. Loading waits up to ten seconds for it. A slice may
contain 1024 calls, not counting copies for a program, and ten ticks may
pass without one. After `LL_SHUTDOWN` the driver has three seconds for
its removal.

The end of a domain needs nothing from the driver. The kernel turns bus
mastering off, removes the vectors, waits for pending transactions and
resets the function if it can. Only then it clears the memory. If the
vectors or the transactions do not end, the memory stays out of use and
the domain does not start again.

Many cards, the 82574L among them, have no function level reset. Such a
card keeps the addresses of its buffers, and the next driver enables bus
mastering before it resets the card. After an abnormal end their heap and
coherent memory are therefore lost until the next boot. The next
generation gets another heap, at most three times.

`tests/fixtures/liblinux/pci.c` drives QEMU's `edu` device in a debug boot
before any network driver runs: refused configuration writes, registers,
both kinds of interrupt and transfers in both directions. Its first three
generations loop, leave their stack and end during a transfer.

## Graphics

A package with the services `LL_PCI | LL_GRAPHICS` (minor 5) runs in the
second place, so it lives beside a network driver. Its manifest and its
session are those of a PCI function. The region holds `ll_graphics`, the
requests and a window of 64 KiB for copies. Why it is built this way is in
[the design](../design/LIBLINUX_GRAPHICS.md), the calls are in
`include/liblinux/graphics.h`.

`src/domain/graphics.hpp` is the service. It knows neither the scheduler
nor the descriptor table, so a hosted test drives it with a model of the
driver. `src/domain/graphics.cpp` connects it to the kernel.

**Files.** The driver names its nodes in the region. They appear below
`/dev/dri` with major 226 and stay over a restart. Open files of the old
driver then answer `ENODEV`, and `poll` answers `POLLERR | POLLHUP`. While
there is no driver, `open` fails with `ENXIO`. Render nodes are open to
everyone, the others to root. A descriptor that the driver makes, a fence
or a shared buffer, is a file of the same service.

One user other than root gets 192 of the 256 files.

**Requests.** There are 64 places. One process gets 24, one user other than
root 40, and eight are left to the kernel itself: readiness, releases and
the picture. The calling thread does user copies and reserves and closes
descriptors, never the worker. The driver stands still until then. If the
thread exits or its process is stopped, the copy fails. The driver cannot
do anything about a failed `LL_FD_INSTALL` or `LL_FD_CANCEL`, so these two
always succeed: the worker fills the descriptor itself, and a file that
found its descriptor closed is released at once.

A thread may exit between an answer and its collection. The number or the
mapping in that answer goes back to the driver as a release.

**Long calls.** An `ioctl` or `mmap` waits in place for two milliseconds. Then the
thread sleeps on a wait key of its place and the same call is dispatched
again when there is news, or after 20 ms. So a fence that never comes
holds no CPU. A signal does not end this sleep by itself. The call comes
back, tells the driver with `LL_CANCEL` and returns what the driver
answers, since the driver may be past the point where it can stop. A
thread that comes back with another call gives up the old one.

A wait in place keeps its processor. The driver may need another thread of
the program meanwhile, to copy memory for it, and that thread needs a
processor too. This is why `mmap` sleeps. `open` and `read` wait in place,
for ten seconds at most, because the driver answers them quickly. If they
hold every processor, the copy is given up after half a second and its call
ends with `EINTR`. A `read` never blocks in the driver: `EAGAIN` puts the
reader to sleep on the file.

**Readiness.** `poll` never waits for the driver. It answers with the last
state and asks the driver when that may be old. An answer other than
"nothing" wakes the file.

**Buffers.** A page set holds up to 1 GiB of single zeroed pages. All sets
together may take half of the memory, those of one user a third, and two
thirds of the 4095 numbers. The
driver, each mapping and the picture hold a reference, so memory that a
program still maps outlives the driver. It stays that program's and is never
part of a new buffer before the last mapping has gone. A mapping of the card's own memory
is refused with `ENODEV` for now. If the card may still write after an
abnormal end, its sets are lost until the next boot.

**The picture.** The native desktop draws into memory of the kernel. Each
part that changed is copied into the buffer that the driver shows, and one
`LL_SCREEN_SHOW` at a time carries the damage. Every new buffer, also after a
restart, gets the whole picture at once. If its size differs, the common part shows.
Presenting succeeds while there is no driver, so the desktop does not notice a
restart. The display has one mode, the size of the first picture and at most
1920x1080, the largest buffer of seat0.

**A test's restart.** In debug kernels root can end the driver with the ioctl
`0x4c47` on an open `/dev/dri/card0`. The supervisor then ends the generation as after a
fault: `OK_LIBLINUX graphics=inject-fault`. It counts as one of the four attempts.

The debug boot of a kernel with an embedded graphics package asks the
driver for its version, makes, maps and frees a buffer and shows two
pictures: `OK_LIBLINUX graphics=live driver=virtio_gpu`.

## Scheduling and recovery

The kernel task scheduler runs the native continuation on CPU 0.
The worker runs in short interruptible slices between calls. Each
transition restores native state before dispatch. A blocking wait uses
the scheduler's timed wait queue, with a pending bit rechecked after
enqueuing. The interrupt service binds the device line. Other drivers
may use it too, since the supervisor asks its own device first. Its
bottom half acknowledges the hardware, coalesces notifications tagged
with the current generation and wakes the task. The worker sees a
logical IRQ and acknowledges its sequence. No driver callback runs
inside the IRQ router.

The PC profile requires a dedicated modern PCI network function at
`00:08.0`, a 16 KiB BAR4, config at offset 0x2000 and notify stride
four. The Arm virt profile discovers exactly one modern MMIO NIC
among 32 transports. Reserve the device exclusively for this experiment
in the guest configuration. Do not load a distribution driver for it.

In the virtio profile, ten watchdog timer returns without a call, more than 64 exits without
parking or a TX head outstanding for 50 ticks end a generation. The
supervisor polls the TX queue before it decides that a head is late.
On x86_64 a jump out of the driver's code ends the generation like any
other fault. NMI, double fault and machine check still stop the kernel.
There is no cumulative lifetime limit on healthy waits. Close admission and
withdraw credit first. Join the IRQ binding, reset and verify status
zero, disable PCI mastering where applicable, retire the private root
and flush translations. Only then scrub the pool and permit fresh
admission. A new worker must present the original MAC. Stale frames,
lease tokens and IRQs cannot name the replacement. Four attempts in a
row are allowed. A generation that has carried the link for a minute
starts the count anew. Debug uses two for the spin and guard trials.

`OK_LIBLINUX net_end=REASON calls=N text="..."` reports each end but an
orderly stop. The text is the driver's last line, copied before the
scrub up to the first byte that is not printable ASCII.

At shutdown COMMIT samples TX completions through the same service.
The native loss count includes accepted frames still pending at the
drain bound. CPU 0 requests stop, wakes and joins the worker before
closing interrupt or scheduler admission. Reset retires outstanding
buffers including RX. Quarantined storage stays charged. Unproved
reset or revocation with no confinement requires fail-stop. Both real
backends assume trusted privileged code and coherent identity DMA.
Neither provides an IOMMU or protection against a worker disabling
physical interrupts. See the [porting plan](../design/LIBLINUX_PORTING.md)
for the missing facilities of a real Linux driver.

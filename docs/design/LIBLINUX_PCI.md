# Giving a driver domain a PCI function

Status: steps 1 and 2 of the order of work below are built. The
[module document](../modules/liblinux.md) describes the result. No Linux
driver uses it yet. It extends the
[driver domain](../modules/liblinux.md), whose first device was a pair
of virtqueues that the kernel owns. Real network cards and the GPU drivers
program registers and memory of their own, so they need a second device
profile. The [porting plan](LIBLINUX_PORTING.md) covers the Linux side.

## What the domain still protects

With virtqueues the kernel builds every descriptor, so a driver cannot name
memory it does not own. With a PCI function the driver writes bus addresses
into the card itself. **Without an IOMMU a faulty driver can therefore
make the card overwrite any memory.** The domain keeps these properties:

| Failure | Virtqueue profile | PCI profile |
| --- | --- | --- |
| Wild load, store or jump of the driver | Ends the domain | Ends the domain |
| Endless loop, lost interrupt | Ends the domain | Ends the domain |
| Wrong bus address given to the device | Refused by the kernel | Not detected |
| Transfer still running when the domain ends | Kernel resets the queue | Bus mastering goes off, then reset |

A PCI package is consequently trusted as much as a native module. It is
accepted only from the boot archive, never from an ordinary user. The
kernel prints `dma=unprotected` when such a domain starts, so a log shows
which guarantee applied. An IOMMU can close this gap later without a change
of the exchange, because the driver already receives bus addresses from
the kernel and does not compute them.

## Two choices per package

A package names a **service** (what the kernel gets: today Ethernet frames)
and a **device profile** (what the driver gets: virtqueues or a PCI
function). They are independent. An e1000e package is Ethernet over PCI and
keeps the frame rings, link record and statistics of `ll_net` unchanged. A
GPU package is a different service over the same PCI profile.

The manifest gains the device profile, up to 256 PCI match entries (vendor,
device and optional subsystem and class) and the heap size the driver wants.
The e1000e table alone has more than a hundred entries.
The kernel picks the first unclaimed function that matches. A package whose
function is absent is reported and skipped. It never takes a function that a
native driver has claimed, and it is offered its functions before native
modules start.

## Exchange

A new MIT header `include/liblinux/pci.h` adds one profile bit and these
operations. Everything else of the exchange stays as it is.

| Operation | Result |
| --- | --- |
| `LL_CLOCK` | Time in nanoseconds and the frequency of the CPU counter |
| `LL_PCI_BAR` | Bus address, size and flags of one BAR. Identity, class and subsystem come from the configuration space |
| `LL_PCI_CONFIG` | Read of 1, 2 or 4 bytes of the function's own configuration space, or a filtered write |
| `LL_PCI_MAP`, `LL_PCI_UNMAP` | A range of a memory BAR in the domain's address space, uncached or write combining |
| `LL_PCI_COHERENT`, `LL_PCI_COHERENT_FREE` | Contiguous memory below an address mask, with its domain address and bus address |
| `LL_PCI_VECTORS` | A number of MSI-X or MSI vectors, or the INTx line, all open |
| `LL_PCI_MASK` | Mask or unmask one vector |
| `LL_PCI_MASTER` | Bus mastering on or off |
| `LL_PCI_RESET` | Function reset. The kernel restores the BARs |

Rules that keep the kernel in charge of the bus:

- Configuration writes may change device-specific registers, the PCI
  Express device and link control fields and power state D0. Writes to the
  command register, BARs, ROM, bridge, MSI and MSI-X registers are refused,
  because the kernel owns them. A refused write returns a status and does
  not end the domain, since Linux drivers probe such registers.
- BAR pages holding the MSI-X table or pending bits are never mapped.
  A driver that maps the whole BAR receives a mapping with that page
  replaced by a read-only page of zeros.
- After `LL_PCI_MAP` register access is an ordinary load or store. It needs
  no exit, so it does not count against the exits of a time slice. This
  profile allows 1024 of them instead of 64, because a probe reads much of
  the configuration space without a pause.

**Streaming DMA.** The heap is at present ordinary scattered memory. For
this profile the kernel allocates it in contiguous runs of 64 KiB or more
below 4 GiB and publishes a read-only table of the runs' bus addresses.
`dma_map_single` becomes a lookup in that table with no exit. A buffer that
crosses a run boundary is copied through a bounce buffer inside the domain.
The profile requires cache-coherent DMA at first, which x86_64 and aarch64
with `dma-coherent` provide. Other machines refuse the package.

**Interrupts.** Each vector has one bit in a pending word of the
kernel. The kernel's handler sets the bit and wakes the worker. The next
event carries all bits that were set and clears them. A message is an edge and needs no
masking by the kernel. INTx is a level, so the kernel masks the function's
line before it wakes the worker and the runtime unmasks it after the
handler returned. A shared INTx line works because the function's own
interrupt status bit decides whether the interrupt is ours. This also
removes today's requirement of an exclusive line on x86_64.

**Time.** Probing a card sleeps for hundreds of milliseconds in total and
may poll a register for up to a few milliseconds. Sleeping is a wait with a
deadline and costs nothing. Polling runs into the end of the slice, which
the kernel already allows once. A driver that needs longer busy polls gets
the same answer as an endless loop.

## End of a domain

The kernel does the following without the driver's help, in this order.
A failure of a step keeps the memory out of use for the rest of the boot.

1. Stop the worker and detach the service.
2. Turn bus mastering off. This also ends message interrupts. Then mask and
   remove all vectors and wait for running handlers.
3. Wait until the function reports no pending transactions, 100 ms at most.
4. Reset the function when it supports that.
5. Only now remove the BAR mappings, zero the domain's memory and give it
   back.

If step 2 or 3 fails, the pages are quarantined and the domain does not
restart.

A function that cannot be reset is silent after step 3, but it still has
the addresses of its old buffers. Linux drivers enable bus mastering
before they reset their card, and in between it may write there. So after
an abnormal end nobody gets that memory again. The next generation takes
another heap. This happens at most three times in a boot, then the domain
stays off. A driver that stopped in order has told its card to forget its
buffers, so its memory comes back.

## Limits to raise

| Item | Today | PCI Ethernet | GPU |
| --- | --- | --- | --- |
| Image | 256 KiB | 1 MiB | 16 MiB |
| Heap | 1 MiB | 8 MiB | 64 MiB and its own object memory |
| Domains at a time | 1 | 2 | 4 |

The image and heap come from the page allocator instead of static storage.
This costs nothing on systems without a driver domain. The one supervisor
object becomes a small table, with one worker per domain, in step 5.

## Order of work

1. **Memory.** Built. Heap and image come from the page allocator. The
   supervisor table waits for step 5, its first user.
2. **Profile and fixture.** Built. The exchange header, the kernel side over the
   existing PCI service, and an MIT fixture that drives QEMU's `edu` device:
   registers, a DMA transfer each way, INTx and MSI. Fault trials: endless
   loop, wild access, end during a transfer, refused configuration writes.
3. **Linux side.** `pci_driver`, managed resources, coherent and streaming
   DMA, interrupt vectors, work queues and MDIO in the liblinux repository.
4. **First card.** Unmodified `e1000e` against QEMU's 82574L on x86_64 and
   aarch64, passing the same operating system network gates as `virtio_net`.
   Then `igb`. Both cards also have a native driver, which gives a
   comparison and a fallback.
5. **Two domains.** `virtio_net` or `e1000e` beside a second package.
6. **Graphics service.** [Its own design](LIBLINUX_GRAPHICS.md), starting
   with virtio-gpu.

QEMU proves the exchange and the driver's logic. It does not prove timing,
cache attributes, resets or interrupt routing of a real machine. Those need
a run on hardware before the profile may be called supported.

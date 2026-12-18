# Kernel services for native modules

Native modules (`native-module-loader.md`) call these kernel exports at run
time. They are the first part of stage K1 of the GPU plan
(`docs/plans/GPU.md`, branch `docs/graphics-plan`). That plan's Linux kernel-API
compatibility layer and the DRM modules it serves need kernel memory, page
runs and DMA.

| GPU plan row | Status here | Exports |
| --- | --- | --- |
| 1 Kernel heap | done | `native_module_allocate`, `native_module_free` |
| 2 Pages | done | `native_module_allocate_pages`, `native_module_get_pages`, `native_module_put_pages`, `native_module_page_references`, `native_module_page_of`, `native_module_page_head`, `native_module_physical_address` |
| 6 DMA, identity domain | done | `native_module_dma_map`, `native_module_dma_unmap`, `native_module_dma_sync_for_device`, `native_module_dma_sync_for_cpu`, `native_module_dma_allocate_coherent`, `native_module_dma_free_coherent`, `native_module_dma_coherent` |
| Module-to-module imports | done | `OK_MODULE_REQUIRES` (see `native-module-loader.md`) |
| 3 vmap, `ioremap`, write-combining | not yet | needs a kernel mapping layer (below) |
| 8 Kernel threads, work queues | not yet | needs sleeping kernel contexts |
| 9 Timers, `msleep` | not yet | the same |
| 10 Mutexes, wait queues, completions | not yet | the same |
| 11 RCU support | not yet | needs per-CPU quiescent-state reports |
| 13 User copies | not yet | needs a calling process, which K2's module character devices supply |

The declarations live in `ok/core/module_services.hpp`. The implementation
is `ok::memory::ModuleMemory` (`ok/memory/module_memory.hpp`,
`src/memory/module_memory.cpp`), and the exported wrappers are in
`src/core/module_services.cpp`. Each profile's DMA policy is in
`ok/arch/dma.hpp`.

## Ownership and accounting

`NativeModuleLoader` owns one `ModuleMemory`. `Kernel::boot` binds it to the
frame allocator, the slab (`MemoryManager::objects()`) and the direct-map
offset.

Every module slot (16, the loader's table size) has two accounts:

- a heap account in bytes: the slab class size of each object, or its pages
  for large objects;
- a page account in frames.

Limits apply to each module:

- the heap account allows the slab's own page limit (a quarter of the managed
  frames);
- the page account allows half of the managed frames.

A slot's accounts must be empty when a module loads into it. When a module
unloads (after `exit` and its destructors), or its `init` fails, and either
account is still above zero, the loader marks it `defunct`:

- its image is never released and its name is never reused;
- a page run's last reference may still be in another module;
- a device may still write a DMA buffer.

`NativeModuleInfo::memory` reports bytes, objects, frames and runs.

Calls that charge memory take the module's own `NativeModuleContext`, the one
`init` received. The loader resolves it by slot and generation; a stale or
foreign context is refused with `denied`. Every call may run on any CPU.

## Row 1: heap

`native_module_allocate(context, size, allocation)` returns a zero-filled
object from the slab:

- aligned to its class (16..1024 bytes, a page above);
- charged to the module.

`allocation` is `kernel` or `atomic`; `atomic` may use the slab's frame
reserve. `boot` belongs to the kernel and is refused. Nothing waits yet, so the
two contexts differ only in the reserve.

`native_module_free(context, object, size)` takes the size given at
allocation. The slab refuses a foreign, misaligned, wrong-size or double
release, and a release the module's account does not cover, without changing
state. Linux's size-less `kfree` keeps the size in the compatibility layer.

## Row 2: page runs

`native_module_allocate_pages(context, order, allocation)` returns the head
frame of a run of 2^order frames, order 0 to 10 (4 MiB). The run:

- is physically contiguous;
- is aligned to its own size;
- is zero-filled;
- holds one reference;
- is charged to the module's page account.

Each frame's `PageDescriptor` has kind `module_page` (6):

| Field | Meaning |
| --- | --- |
| `flags` | the order, plus `module_page_head` on the first frame |
| `pins` | the allocating slot + 1 |
| `references` (head only) | the reference count |

Other calls:

- `native_module_get_pages` and `native_module_put_pages` take and drop
  references on the head, under the `module_pages` lock (rank 71). Any
  module, or the kernel, may hold references. The last put returns the run
  under the frame lock and uncharges the module that allocated it, whoever
  drops it.
- A put on a tail frame, a stale handle (the run was freed) or a frame of
  another kind is refused (`invalid_argument`).
- `native_module_page_of(address)` returns the module frame holding a kernel
  address (head or tail; `not_found` for other memory).
- `native_module_page_head(page)` returns its run's head.
- `native_module_physical_address(address, size)` accepts any allocated
  kernel RAM. It returns `address - direct_offset`: the MIPS KSEG0 and
  CKSEG0 offset there, identity elsewhere. Free frames and addresses outside
  managed RAM are refused (`fault`).

`struct page` stays the compatibility layer's own descriptor; it maps to these
handles.

## Row 6: DMA through an identity domain

- Bus address = physical address.
- No IOMMU domain or bounce buffer: a range above the device's mask is
  refused (`unsupported`).
- Every range must be allocated kernel RAM: module pages, slab objects or
  module image memory.
- Nothing is recorded per mapping. `unmap` and the syncs take the bus address
  back to the direct-map address and do only the cache work.

The cache work is a static policy (`DmaCachePolicy`) per profile. The plan,
`dma_cache_operation(direction, handoff)`:

| Direction | To the device (map, `sync_for_device`) | To the CPU (unmap, `sync_for_cpu`) |
| --- | --- | --- |
| `to_device` | write back | none |
| `from_device` | write back and invalidate | invalidate |
| `bidirectional` | write back and invalidate | invalidate |

An invalidation writes back and invalidates the partial lines at an
unaligned range's edges, so bytes outside the range survive. Every handoff
also issues the profile's barrier (`mfence`, `dsb sy`, `fence iorw,iorw`,
`dbar 0`, `sync`).

| Profile | Coherent | Cache work | Coherent buffers |
| --- | --- | --- | --- |
| x86_64, i386 | yes | none | the direct-map address |
| aarch64, arm32 | yes: QEMU virt marks its virtio and PCIe nodes `dma-coherent` | none | the direct-map address |
| rv64, rv32, loongarch64 | yes (virt) | none | the direct-map address |
| ppc | yes (e500 snoops) | none | the direct-map address |
| mips, mips64 | no (Malta, no coherence manager) | `cache` Hit_Writeback_D, Hit_Invalidate_D, Hit_Writeback_Inv_D per SYNCI_Step line | the KSEG1/CKSEG1 alias, 0x20000000 above the KSEG0/CKSEG0 frames |

The table describes the QEMU boards the kernel supports. A bare-metal board
changes `DmaTraits`, not the callers.

Coherent buffers work as follows:

- `native_module_dma_allocate_coherent(context, size, mask)` takes the
  smallest page run that holds `size`. It zeroes the run, then writes it back
  and invalidates it whole, so no dirty line can later overwrite what the
  uncached alias or the device writes. It returns the CPU alias, the bus
  address and the head.
- `native_module_dma_free_coherent` checks that the alias and the bus address
  still match the run, and refuses with `busy` while another reference holds
  it.

`native_module_dma_coherent()` reports the profile's coherence;
`native_module_dma_mask(bits)` builds a mask.

## Locking

One new lock rank, `module_pages` (71, class A, one lock):

- A heap account is charged only under the slab lock (`slab`, 72).
- A page account is charged only under the frame lock (`frame`, 74), so each
  account has one serializing lock whichever CPU calls.
- A run's reference count (`references` of its head descriptor) changes
  under `module_pages`. The last put releases the run under `frame`, nested
  inside. A compare-exchange would not link on i386 (no CMPXCHG, no
  libatomic).
- Descriptor owner fields are written before the run is handed out, and read
  under `module_pages` at the last put.
- `memory_slot` reads the loader's table by slot and generation without the
  big kernel lock. That is sound because a module calls only with its own
  context while it is loaded.

## Evidence

Hosted model, `scripts/test_module_memory.py --sanitize` (scope=model), over
host-backed RAM:

- binding;
- per-slot heap and page accounts, limits and refusals;
- page-run descriptors, lookups and references across owners;
- physical and back with a MIPS-style direct-map offset;
- the cache plan with a recording non-coherent policy and a coherent one;
- coherent buffers;
- `DmaTraits`/`DmaCache` for all ten profiles.

A race build (`OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`) has four host CPUs
dropping 4,000 references on one shared run while each allocates and releases
its own runs and objects. The run is freed once and every account returns to
zero.

In-guest (scope=hardware), the debug kernel's `module-services` test point
loads the fixture module `ok-fixture-memory` (`tests/kernel/modules/memory.cpp`,
interface `tests/kernel/modules/memory_fixture.hpp`) and calls it through its
device. The module:

- allocates nine heap sizes in both contexts;
- allocates runs of order 0 to 3;
- maps a run and a heap object in all three directions;
- syncs and unmaps them;
- allocates a coherent buffer;
- checks 26 refusals.

The kernel then checks:

- the charges;
- the bytes behind every handle;
- the physical and bus addresses;
- the uncached alias on MIPS;
- that the cache work ran exactly on the non-coherent profiles;
- that a run the kernel still references outlives the module's drop and is
  uncharged at the kernel's;
- that every frame returns after unload.

It prints `OK_MODULE_SERVICES scope=hardware ... coherent=yes|no
cache_lines=N frames=balanced`. `scripts/qemu_test.py` requires it on all ten
profiles, with `coherent=no` and `cache_lines > 0` exactly on mips and
mips64.

No device performs DMA in this test. A leaked allocation leading to `defunct`
is covered by the loader's rule, not executed in the guest: it would leave the
slot and the frames behind.

## Not yet

- **Row 3: vmap, `ioremap` and `ioremap_wc`.** No profile has a kernel page
  table the kernel can change per page (`native-module-loader.md`, W^X):
  - x86_64 maps the first GiB with 2 MiB blocks and needs PAT for
    write-combining;
  - the Arm and RISC-V kernels map RAM by identity or not at all;
  - MIPS uses KSEG0/KSEG1;
  - LoongArch uses direct-map windows;
  - PowerPC uses TLB1 entries.

  A vmap window with 4 KiB entries and lazy TLB shootdown, x86_64 first, is
  the next K1 step.
- **Rows 8 to 11.** Kernel threads, work queues, timers with callbacks,
  `msleep`, sleeping mutexes, wait queues, completions and RCU grace periods
  all need kernel contexts that can block. Today kernel "threads" are
  scheduler records driven by the kernel tick
  (`scheduler.md`), and every wait is a user thread's.
- **Row 13: user copies.** The kernel's copies take an address space
  (`ok/user/uaccess.hpp`). A module gets one only from a call made by a
  process: a K2 character-device `ioctl`. The test point runs at boot, before
  any user address space exists.
- Per-device IOMMU domains and bounce buffers (K5).

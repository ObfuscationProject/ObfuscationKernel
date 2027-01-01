# Memory Management

`ok::memory::FrameAllocator` provides fallible, bounded physical frame ownership
bookkeeping. It does not discover RAM, install page tables, pin DMA memory or
invalidate TLBs. The native architecture backends and the software mapping models
have separate execution and lifetime requirements.

## Frame allocation

`initialize(regions, page_size, metadata)` accepts an unordered, potentially
overlapping map of half-open byte ranges. The page size must be a nonzero power
of two and all range endpoints must fit in `uptr`. Zero-length regions are
ignored. Usable regions form a union; every non-usable region takes precedence
regardless of map order. A page is eligible only if every byte belongs to usable
memory and no byte is reserved. Adjacent usable fragments are joined before
alignment, duplicate regions do not duplicate frames, and holes consume no
frame metadata.

Metadata is runtime-sized and caller-owned: a range table, a free bitmap and one
24-byte `PageDescriptor` per eligible frame. `metadata_bytes(regions, page_size)`
returns the exact requirement and `metadata_bytes_for(frames, ranges)` the bound
for a known shape; `FrameMetadataStorage<Frames, Ranges>` is a correctly aligned
static buffer for models and fixed arenas. Storage smaller than the requirement
returns `StatusCode::no_memory`; no usable tail is silently discarded and no
arbitrary region is chosen. Every check precedes the first metadata write, so a
failed initialization preserves the previous allocator. A live allocation or promise
prevents reinitialization with `StatusCode::busy`.

Each successful allocation returns a `PhysicalFrame` containing its address,
index, allocator identity and generation. Release checks all four fields. A
foreign handle, changed address/index, double release or stale handle after slot
reuse is rejected without changing accounting. The generation sequence survives
reinitialization and exhaustion fails instead of wrapping to a reusable value.
`descriptor(frame)` returns the descriptor of a live exact handle; the allocator
clears its reference, pin, kind, flag and file location fields on every allocation and never
interprets them. `index_of(address)` and `handle_at(index)` map between frame
addresses and live handles. `allocate(account)` and `release(frame, account)`
charge a `ChargeAccount` (owner, limit, peak) before a frame is handed out; a
quota failure is distinct from exhaustion and leaves both unchanged.
`allocate_contiguous(count, ...)` returns physically adjacent frames within one
range for metadata and buffers that need a single span.

`PhysicalFrame::address` and `PageMapping::physical_address` hold supervisor
direct pointers. MIPS uses KSEG0 and both PC profiles use [high direct
maps](../design/LOW_USER_ADDRESSES.md). Other profiles use physical addresses
directly. Keep firmware ranges and DMA addresses physical.

The allocator is immovable and must outlive its handles. Any CPU may call it
with interrupts masked, outside interrupt top halves: its own lock (rank
`frame`, the innermost memory lock, `ok/smp/lock.hpp`) covers the bitmap, the
counts, the generation sequence and each descriptor's generation, and
`descriptor()` checks the exact handle under it. A descriptor's other fields
belong to the frame's current owner, which changes them under its own lock. The
used count is an atomic word read without the lock. This does not enforce
mapping references or protect against a malicious kernel caller fabricating a
complete valid handle. Callers must retire all translations, references and I/O
pins before releasing a physical frame.

File cache growth, dirty transitions and eviction update per-CPU totals
for procfs. Only pressure-enabled builds also update the frame allocator's
shared counters, including on mapped writes.

Each user promise needs user quota and physical backing. The frame lock
counts all backing, including unused local credit. On SMP a cancellation
can leave up to eight backed pages per CPU and allocator for reuse
(128 pages, 512 KiB at 4 KiB pages and 16 CPUs). The transfer allocates no
frame. The pool includes this bound in quota admission.
A local reserve consumes spare credit and a local cancel restores it.
A hit writes only the local row.

Before a quota refusal, cross-CPU shortage or exact charge query, the
pool consolidates all its windows in pool, frame, credit order. A physical
allocation that would fail first sweeps every CPU, offline ones included,
returning spare backing and retaining active promises as recalled credit.
A deposit takes the frame lock, so a concurrent cancellation cannot reopen
a swept window until the decision is complete. Commit exchanges one
promise for one frame. Undo restores one promise. Neither a user request
nor a contiguous allocation loses capacity to slack. The physical free
count includes promised frames until commit. The pressure controller
collects credits before sampling physical headroom so an idle credit
cannot trigger reclaim.

On SMP, for pools of at least 128 frames each CPU caches up to eight
recently freed 32-bit indexes. Under the frame lock, single allocations
check reserves and promises first, discard occupied hints, then fall back
to the bitmap. Reuse issues a fresh generation. Contiguous allocations and
other CPUs can take the same free pages immediately. A successful
reinitialization clears all hints. Offlining needs no drain.

Anonymous faults commit up to sixteen adjacent reservations under one
`page_pool` then `frame` acquisition. The returned prefix includes only
successful exchanges. Tight physical or quota headroom limits the batch
to the faulting page. Both locks drop before zeroing or publishing the
slice. A failed update restores one promise per unpublished frame.
Unmapping releases a prefix under the pool lock, dropping the frame lock
at least every 64 records. File pages still stop the prefix for separate
retirement, and pins still defer the last release.

On physical pressure the allocator drops the frame lock, reclaims clean
unpinned pages from idle file caches and retries once if it freed pages.
For a busy cache it records a request. The provider returns eligible
pages at its next handoff, including a checkpoint suspension. A generation
counter lets the VM detect this pressure even if the handoff completes
during rollback. Neither allocation nor eviction enters the filesystem or
starts write-back. This covers
slab and large objects, file data and metadata caches, process and thread
storage, entry stacks and registries, retirement storage, secondary CPU
stacks, module images, staging and module pages. Through the native pool
it also covers table pages, kernel object runs and leases, shared memory
files, ordinary mapped files, clock pages, user frames and private copies.

`MemoryManager::initialize(map, page_size, direct_offset)` is the boot form: it
carves the metadata from the top of the highest usable range of a normalized
`PhysicalMemoryMap`, reserves that carve and manages every other usable page.
The map must contain only RAM the supervisor can already access.
`metadata_region()` reports the carve. The model form takes caller storage.

## Kernel objects

An `ObjectPool` clears each new backing page before installing its metadata
and clears each used slot after destruction. A free slot is therefore
already clear when placement construction starts. The pool lock protects
both transitions.

`SlabAllocator` (`ok/memory/slab.hpp`) is the general kernel object allocator.
Objects up to 1024 bytes use the power-of-two classes 16..1024 in slab pages
(252 slots of 16 bytes down to 3 of 1024); larger objects take physically
contiguous frames. Objects are zeroed and aligned to their class (large objects
to a page). Each slab page holds its partial-list link, free count and slot
bitmap in a 64-byte header, and is identified by its `PageDescriptor` (kind
`kernel_slab`, class in `flags`, live objects in `references`); large runs are
kind `kernel_large` with the page count on the head.

It follows the allocation contract below:

- Owner: the `MemoryManager`; `initialize_objects()` runs after the boot form and
  refuses the model form, whose frames are never dereferenced.
- Accounting: every held frame charges the allocator's page account, limited to
  a quarter of the managed frames; every object charges its caller's
  `ChargeAccount` in bytes of its class (or pages for large objects).
- Allocation context: `boot`, `kernel` and `atomic`, on any CPU with interrupts
  masked, outside interrupt top halves; one lock (rank `slab`) covers the class
  lists, the slab headers, the page account and the counters, with the frame
  lock inside it. Only `atomic` may take frames from the reserve of 1/128 of the
  managed frames (16..256) that the others must leave free. Nothing blocks yet.
- Reclamation: a slab page whose last object is released returns to the frame
  allocator unless it is its class's only partially used page; large objects
  return their frames on release. Failure returns `no_memory` and counts in
  `accounting().failures`. Slab failure never selects a victim.

The node-owned [page cache](filesystem.md#page-cache) draws its
pages from the same allocator (kind `page_cache`) and its index from this slab.
Durable ext4 checks page charges and free frames before a cache miss
allocates. Its [write-back tickets](ext4-storage.md#what-can-be-pending)
drain dirty data outside the allocator. Reclaim in the allocator itself
still releases only eligible clean pages.

Native modules allocate through `ModuleMemory` (`ok/memory/module_memory.hpp`,
[module services](module-services.md)):

- slab objects charged to a per-module heap account;
- page runs of kind `module_page` with a reference count on the head frame,
  charged to a per-module page account;
- identity-domain DMA over both.

Release checks the page kind, class, slot alignment, slot occupancy and the
owner's charge, so foreign, misaligned, wrong-size and double releases fail
without changing state. Slot reuse inside one page is not detected; callers that
need stale-handle detection keep using the generation-checked `ObjectPool`.

## Boot map and VM scope

`kernel_main` discovers the boot memory map once, before translations change,
and passes it to `Kernel::boot` through `KernelConfig::physical_memory`. All ten
profiles have a loader contract: BIOS E820 (x86), FDT (aarch64, arm32, RISC-V,
PPC), a UEFI system table naming an FDT (LoongArch) and the Malta board table
sized by the PROM environment (MIPS). Firmware reservations, the loader tables,
the linked image, the boot stack and page tables, page zero and the platform
device windows are reserved explicitly; RAM outside the profile's managed window
is recorded as excluded. See [discovered boot memory map](../qualification/BOOT_MEMORY_MAP.md).

The discovery workspaces and the first decoded firmware copy live on
the boot CPU's 1 MiB stack until discovery returns. Only the qualified
copy, normalized map and report state persist. The [footprint tables](../qualification/MEMORY_FOOTPRINT.md)
separate fixed image storage from later page charges.

A freestanding `Kernel::boot` without a product-grade map fails with
`not_found`. The synthetic 64 MiB map starting at 1 MiB exists only in hosted
model builds, whose frame addresses are never dereferenced.

The software mapping/copy models (`LinearAddressSpace`, `PageTable`,
`UserAddressSpace`, `VirtualMemoryManager`) live with the kernel's roadmap tests
and test points in `tests/kernel/model/vm_model.hpp`; this module keeps no fixed
user page or mapping tables. `TranslationMode` records the
selected profile (`linear`, `paged`, `higher_half`); selecting a value does not
activate a hardware address space. Architecture page-table operations should use
constrained templates/static dispatch rather than a virtual interface solely to
share hot-path implementation.

The native user runtime also provides a [bounded anonymous VM slice](../qualification/NATIVE_VM.md)
and [copy-on-write fork](../qualification/NATIVE_COW_FORK.md), with eager fork copies
behind `--native_cow_fork=n`.
In kernel builds its page pool draws from the kernel allocator; hosted model
builds use host storage. The firmware pool sets the user quota once to
free frames at activation less the greater of 256 frames and one sixteenth
of free frames. Kernel objects can borrow unused, unpromised capacity
beyond that reserve. Wait objects,
their leases and generation numbers share demand-allocated pages. Each
pool keeps only a pointer index and accounting when empty. Hardware
mappings and acceptance tests are distinct from the software VM models.

Contiguous frame searches start after the previous run and wrap once.
They can use a freed run across the hint, never across a range boundary.
On allocation pressure the native process and entry-stack providers drop
the frame lock, trim empty wait pages and retry once. Live allocations
stay put. Fragmentation can still prevent a sufficiently long run.

## Locks and user-access windows

All ten execution backends check the user interval and resolve each
page before passing its in-page run to `ok/arch/bytes.hpp`. A failed
lookup still stops the transfer at that page. The caller owns the
window, fault handling and accounting for completed chunks.

The freestanding memory entry points, page allocator and COW path use
the same RAM operations. On x86 forward copies and fills use repeated
native words and a byte tail. Backward moves keep DF clear. Other
profiles align the destination and use naturally aligned words, assembling
a misaligned source from bytes without reading outside the interval.
These operations use integer registers and are unsuitable for device MMIO.

The [ranked locks](locking.md) protect allocation even on paths that
run without the big kernel lock. See `include/ok/smp/lock.hpp`.

| Rank | Lock | Covers |
|---|---|---|
| 60 | `entry_stack` | `KernelEntryStackPool` records and per-CPU active slots; a slot is reserved under it, its canaries written and its backing cleared outside it |
| 62 | `mm_retire` | the retirement quarantine's slot state words; a slot is popped (reserved or claimed busy) under it and its tables and frames are retired after unlocking |
| 64 | `arch_spaces` | a backend's address-space slots, space ids and TLB generation bumps |
| 66 | `shared_files` | the memfd and named file table, mount charges, published page indexes and retirement state |
| 68 | `object_pool` | one `ObjectPool`'s pages, slot generations and counters |
| 70 | `page_pool` | `NativePagePool` quotas, counters and the reference, pin, file location and flag fields of native descriptors. Object runs are reserved under it and zeroed after |
| 72 | `slab` | the slab allocator |
| 73 | `reclaim` | cache registration, provider exclusion and clean eviction |
| 74 | `frame` | the frame allocator |
| 75 | `promise` | one CPU's active, spare and recalled promises |

Each process's address space has a class B gate, `ProcessResources::mm` (rank
`mm`): VM records, the program break, the memory limits and the publication of
`native_space` (a seqcount) change under it. Writers hold the gate during
`remap`, `protect`, `update_space` and `destroy_space`. Anonymous mmap reserves
user quota, physical backing and directory records. Large inaccessible
Linux mappings can start with just an area, as described below. A hardware fault
commits the faulting page and up to 15 consecutive reservations with the
same mode. If either unpromised physical memory or unused user quota is
smaller than that window, it commits just the faulting page. One pool hold
and one nested frame hold convert the exact prefix. Zeroing runs outside
both locks, before publication. Kernel copies stay within the requested
transfer, including for linked images. A failed table update restores
both records and charges. Eager file fills run outside mm, followed by
a placement and quota recheck under mm.

Fork promises separate frames for deferred private pages. A shared
anonymous reservation is backed once before sharing. Resident private
pages shared by copy-on-write need no second charge at fork. Reserving a
full duplicate would reject large processes that exec without writing
most of their address space. A write reuses an exclusive anonymous frame
or charges a new copy then. If an mmap or user fault runs out of memory
while reclaim is deferred, it drops its VM locks and staged ownership,
allows up to 10 ms for a handoff and tries once more against the current
mappings. The wait also has an iteration bound. Nested heap edits that
already hold mm cannot wait here. If a copy still cannot be funded, the
old mapping and the other process's data remain intact. By default an
unfunded user fault follows the faulting process's SIGSEGV path.
With [memory pressure](memory-pressure.md) enabled, an unfunded COW or
compressed fault at zero headroom requests reclaim and retries. Fork
retains each packed record separately, without buying another promise.
A kernel copy reports a fault or the prefix transferred. The [hosted pressure checks](../qualification/astra-memfix.md)
describe the limits of the 64 MiB model.

Read-only segments of immutable linked archive files and their read-only
private file mappings use a weak cache keyed by archive address and the
portion of the page backed by file bytes. The loader borrows the immutable
archive prefix for ELF admission. Linux exec reuses the segment list checked
by the static or dynamic inspector. Exec backs the main and interpreter
entry pages, initialized TLS templates and top of the stack before creating
the space. Whole BSS pages can stay cold. A fault can install up to 16
contiguous pages of one area with one table update. The window can extend
backward by up to eight cache hits. On a miss, the first four pages from the
fault forward may need a copy. All other neighbours require hits. Each copy
zeroes padding. For single lookups, SMP checks eight direct-mapped weak
page handles per CPU before consulting a 512-slot [RCU index](rcu.md).
UP copies the entry under the cache lock. In both cases the pool checks
the exact generation and acquires a reference after lookup. A warm window
copies weak handles in one read section and retains the matching prefix
in one pool visit. A failed update returns each reference or restores its
reservation before a single-page retry on memory pressure. The cache owns
no extra frames and a private write always copies away from it. Mutable
files, including durable ext4 files, retain eager file-byte snapshots.
Private snapshots clear the partial page past EOF. Full pages are filled
before publication and need no preliminary clear. A failed read discards
the unpublished snapshot.

On x86_64 a sole Linux caller can populate a deferred archive reservation
within the pinned return budget. The fault must be a non-present user read
on R or RX memory, or an instruction fetch on RX memory. The mm hold covers
the lookup and the same population and publication transaction used by
ordinary dispatch. Borrowed address spaces, provider mappings, aging and
sampling still require ordinary dispatch.

User translations are reached through windows (`ok/smp/bringup.hpp`). A user
entry opens a user window, and every kernel user access (`copy_*_user`,
`user_range`, `user_word`) a kernel window, before it validates its space in
the slot table. The three fixed registries acquire pages up to 2,065 slots.
A published page stays in place until idle shutdown. A failed expansion
leaves the previous handles usable. On x86_64, aarch64 and rv64 the writer publishes initialized
leaf tables with release stores. Software walks, including driver invalidation,
load the directory entries with acquire ordering. To revoke access the writer
updates or clears the leaf, advances the TLB generation and calls
`quiesce_root`. This kicks user windows and waits for kernel windows before a
frame can be freed or a conflicting permission granted. Backends refuse writes
to a copy-on-write page. `ok/user/uaccess.hpp` resolves the page under mm and
retries, with a final attempt holding mm.

On i386, x86_64, aarch64, arm32, rv32 and rv64, each space tracks the
directory slots that own leaf pages. Deferred mappings acquire any missing
leaf tables at admission and leave their entries absent until touch.
A range edit reuses its last leaf table until it crosses a directory
boundary. A staged installation drops a cached miss. The index includes
leaves added by mapping updates and device faults. Unmapping the last page keeps its leaf
installed. Retirement visits these slots after translation users have left.
ARM32 tracks a group of four coarse tables per backing page. On x86_64
PML4 slot 511 shares the high supervisor branch, and slot zero links a
private PDPT with two directories. On i386 the first two PAE slots
serve the same purpose. Sv39 on rv64 also has two private middle tables.
Indexing all 1024 slots keeps user
mappings a GiB apart independent through remap and retirement.

Exec and exit validate exact frame tokens in runs of up to 64 before
destroying the space. After the table drains, ordinary references retire
in bounded runs under the pool and frame locks. File aliases follow their provider's
release protocol. A failed discharge records the consumed prefix and the
owners still pending for retry. Failed table retirement still pins the
borrowed directory. Unmap uses the same release path for its validated
slice after the backend accepts the change. The [hosted lifecycle checks](../qualification/NATIVE_COW_FORK.md)
bound the work for a small pipeline process.

## Verification

```sh
python3 scripts/test_frame_allocator.py
python3 scripts/test_frame_allocator.py --sanitize
python3 scripts/test_physical_map.py
python3 scripts/test_physical_map.py --sanitize
python3 scripts/test_slab.py --sanitize
python3 scripts/test_boot_memory.py --sanitize
python3 scripts/test_translation_windows.py
```

The frame, slab, page pool, object pool and entry stack runners also build a
race model (`OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`) whose host threads stand in
for CPUs on the real locks; `test_translation_windows.py` races windows against
a writer whose frees are poisoned. Both are model coverage only.

The hosted suites test reserved overlap, sparse/duplicate/adjacent regions,
unaligned bounds, maps larger than the former fixed table, many-range maps,
undersized metadata, exhaustion, initialization rollback, address wrap,
foreign/stale release, charged allocation and quota failure, contiguous runs,
descriptor reset, the boot metadata carve over host-backed RAM and a
deterministic byte-coverage oracle over 200 maps in both input orders. The slab
suite covers every class, release validation, reclamation, page and owner
limits, the atomic reserve, large objects and the boot policy.

In debug kernels the `memory/discovered-ram-frames-and-objects` test point
writes and reads back a two-frame run and one object of each class plus two
large objects through the booted kernel's allocator, on every profile under
QEMU. It touches real guest RAM through supervisor addresses; it does not
qualify user mappings or DMA. The shared freestanding checks are also reached by
`test_memory` through `kernel_main` in debug builds and `xmake qemu-test`. These
are allocator bookkeeping checks even when run in QEMU; they do not establish
real RAM discovery, hardware mappings or process isolation.

## Memory locking

Linux mlock, mlock2 and munlock round out to page boundaries. Under
the address-space gate, each locked mapping page counts once against
RLIMIT_MEMLOCK, including aliases at different addresses. Unmap and
replacement release the old charge. Root bypasses the limit on explicit
requests. A zero soft limit gives EPERM, a short limit or missing page
gives ENOMEM. Module fault mappings cannot guarantee residency.

mlockall accepts CURRENT, FUTURE or both. CURRENT covers the native
mapping records and sparse arenas, preserving PROT_NONE. FUTURE applies
to new mappings and heap growth. A locked tail grows resident on
mremap and stack growth checks the charge before expansion. munlockall
clears both current locks and the default for new mappings. Fork and
successful exec clear memory locks. A vfork borrower shares the lender's
address space.

Ordinary locking populates before marking pages. ONFAULT with mlock2 or
mlockall charges and marks untouched demand pages immediately but leaves
their first access to supply the frame. Present and restored pages stay
resident. A failed population can leave resident pages without changing
the previous lock set.

## Linux file mappings

For Linux System V shared memory see [shared segments](sysv-ipc.md#shared-memory-budget).
They use shared file pages. The IPC identifier, attachment masks and
detach rules belong to the IPC service.


The Linux mmap and mmap2 adapters recognize MAP_STACK, MAP_NORESERVE,
MAP_DENYWRITE, MAP_EXECUTABLE and MAP_NONBLOCK as hints. NONBLOCK
suppresses POPULATE. MAP_LOCKED stages resident pages even with NONBLOCK
and charges RLIMIT_MEMLOCK under mm. A zero allowance gives EPERM and
a short allowance gives EAGAIN for unprivileged callers. Fault-only
module mappings cannot be locked. MAP_GROWSDOWN returns EINVAL because
the growth fault path and guard gap belong to the initial stack alone.
Anonymous mappings ignore the fd
and aligned offset. MAP_FIXED_NOREPLACE checks the exact address under mm
on each placement pass. A collision with a page record, reserved area or
module mapping returns EEXIST. Write-only Linux requests use read/write
translations. The ban on writable executable pages still applies.

A fresh Linux private anonymous PROT_NONE mapping larger than 48 pages
can occupy a `page_unbacked` area without page records, promises or leaf
translations. Placement, stack growth, brk, RLIMIT_AS and procfs include
this space. Fork copies the area. A fixed mapping replaces its slice and
munmap can cut holes. Reservation and removal of unbacked slices edit the
area list in place after checking capacity. Mprotect that grants access builds the new records
and reserves backing before publication. A failed page-table update
refunds the promises. Changing an already backed page to PROT_NONE keeps
its contents. This does not expand the architecture's user window.

See [memory advice](../abi/linux-seek.md#allocation-and-access-hints)
and the [program comparison](../qualification/LINUX_PROGRAMS.md).

The regular files of all RAM filesystems and memfds share the native file store. File growth
allocates whole user frames on demand at resize or write time. These
filesystems reserve their share before staging frames, including concurrent growth and
frames awaiting retirement. If the last reference goes away while a frame
is pinned, the pool carries the mount charge through the final unpin.
Their limit is half the managed frame count.
The native user page quota still applies, preserving the kernel reserve.
The charge belongs to the mount across changes of owner. Aliases share a
canonical frame. Private copies and inaccessible mapping records use the
process's user frames and count towards its address-space limits.

The pool marks a canonical frame shared and records its file slot and page
number in the descriptor. A separate flag distinguishes these frames from
anonymous shared memory and revocation placeholders. The location uses 16 bits
for the slot and 48 for the page number. The pool checks the allocator token
before returning it. The store checks the published extent and exact token at
that location, so a staged page, stale handle or foreign store cannot acquire
an alias. Detaching a page clears its location even if a pin or refused
release keeps the frame alive. Private page retirement skips the file table.

The index holds frame tokens and alias counts in single-page leaves. The
first leaf is its own root. Larger files add single pages of pointers as
needed. Existing entries stay in place through growth and the tree loses
empty branches on shrink. Unpublished entries also hold any frames whose
rollback release failed. Housekeeping checks a count of files with pending
tails or failed final releases before walking the table for retries.

MAP_SHARED on a named file uses the same frames as descriptor I/O. A
read-only description cannot grant shared writes, including by mprotect.
MAP_PRIVATE takes a snapshot. Fork inherits both kinds and each mapping
keeps the file alive independently of its name and descriptors. Extending
a named mapping with mremap is unsupported.

Named-file shrink checks for pins on whole pages beyond the new end before
changing translations. It revokes those pages under each address space's
mm gate, drops the aliases and checks pins again before committing.
Shared futex waiters pin their exact frames, so a shrink across a waiter
returns EBUSY. A successful shrink zeroes the tail of the last partial
file page. A whole page beyond EOF, including
one mapped there initially, stays inaccessible. A Linux user fault there
delivers SIGBUS (signal 10 on Linux MIPS, 7 on the other Linux profiles)
to the faulting thread. After regrowth a fault installs the new
page or a fresh private snapshot. A kernel copy or futex lookup can restore
the page without a preceding user access.
A thread or signal handler whose code lies in such a page is entered once
the page is back; past EOF the refused entry is a file fault like any other.
Recovery for a kernel access walks the mapping records and ends at the first
hole, so mapped pages bound its cost, never the requested length.
The trap capture drops `mm` to make a socketcall's argument words readable
before it reads them, as no page can be restored under `mm`.

Until commit, the runtime keeps the old directories for rollback. A later
space, an alias release or a new pin can refuse the shrink. The runtime
then restores the original translations and aliases. If a sibling changed
the directory or the backend refuses restoration, the next fault can
restore the shared page or the original private contents. A refused
release during rollback stays in the retirement quarantine for retry.
After commit a failed canonical release stays charged in the old file
index for retry.

Invalidation needs a directory and a retirement slot for each affected
space, plus one inaccessible frame per space with shared translations.
Only these placeholders use the full 32-bit reference count, so a space
can revoke more than 65,535 virtual pages together. The quarantine keeps
one slot per process for a shrink beside the slots that mmap, exec and
stack growth use, so a shrink cannot exhaust theirs. Allocation pressure
can still refuse a shrink.

Memfds retain their previous rules. Mapping a whole page past EOF is
refused, and ftruncate returns EBUSY if it would drop an aliased or pinned
page. A private memfd snapshot remains independent.

### Ordinary shared files

Writable durable ext4 mounts with a bound page cache accept MAP_SHARED
on regular files, including read-only mappings. Other providers still
refuse ordinary shared mappings. On ext4 MAP_PRIVATE keeps its eager
snapshot semantics, including its previous treatment of EOF. A descriptor
must allow reading. Shared write permission, whether requested at mmap
or later by mprotect, requires a writable description at mmap. Ext4
also checks the inode and the range up to EOF before granting write
authority. Unsupported flags such as noatime on an extent inode and
ranges containing unwritten extents prevent writable shared mappings.
A read-only mapping of such a range stays read-only.

The runtime keeps one native frame per retained node and aligned 4 KiB
offset. Hard links, independent opens and fork share that frame. The
[provider rules](ext4-storage.md#mapped-file-io) make it authoritative until
its last alias and pin go away and write-back succeeds. Unwritable pages
are dropped once the file has no link, mapping or open description, and at
[shutdown](ext4-storage.md#mapped-file-io). A private
snapshot reads the current contents through the same provider. The shared
frame uses the native user quota, with one address-space charge per alias.

The fixed runtime tables hold 64 files, 1024 distinct pages and 4096
aliases in total. Each process can hold at most 1024 aliases across
ordinary shared files, including staged mappings and pages beyond EOF.
Fork charges the child separately. Under the existing alias lock, a hash
of the owning process selects a chain of exact owner pointers. A new alias
uses a recycled slot or the next unused one. Back links allow direct
unlinking. A detached link keeps its successor until slot reuse so an
in-progress write-back walk can advance. Retirement and rollback return the
alias slots. Unwritten pages retain their file slots even after close.
With 64 such linked files, mapping a new shared file returns ENOMEM
until a slot is reclaimed. All pages, including inaccessible ones, are allocated
during mmap. Limits and failed staging return an error without publishing
partial mappings. Retirement queues clean unused frames for release
by the next drain. There is no eviction of live mappings or swap.
mremap can shrink, but cannot extend or move these mappings.

Writable access starts withheld in every new alias, including fork and
mprotect. The existing fault and kernel copy recovery paths mark the
page dirty before granting write access in place, even with eager fork.
Background write-back takes a bounded FIFO prefix. Explicit sync takes
the entire dirty list for each selected file. Both clear each page's queued bit
before rearming its aliases and quiescing the old translations. A writer
that faults again queues the page for the next pass. Stores before
revocation are visible to the provider. Stores racing the provider can
also reach that pass, and the new dirty entry is preserved.

Holes inside the file read as zero. A write fault does not reserve disk
space. A later write-back may allocate all blocks covered by the page
up to EOF. The last partial page is zero-filled and never extends the file.
A whole page beyond EOF takes the same SIGBUS path as named
shared memory. Shrink revokes whole pages under each owner's mm with one
directory clone and one translation update per affected owner. It checks
pins before calling the provider. A refusal leaves the old size
and bytes available for fault recovery. Successful shrink clears the cut
bytes and drops dirty entries for whole pages beyond EOF so that regrowth
keeps those holes sparse. A captured shrink publishes these changes
before its first wait. Completing later ext4 steps needs no VM frames.
Growth clears the old partial tail again and
makes the retained frames recoverable on a user or kernel fault.
Revocation can fail under
directory allocation pressure or with EBUSY on a pin.

Linux msync accepts MS_SYNC, MS_ASYNC and MS_INVALIDATE. The two timing
flags conflict. Both modes synchronously transfer dirty pages for each
file selected by the range and run its mount-wide ext4 barrier. A failed
file does not prevent the remaining syncs. The cache is coherent, so
invalidate needs no reload.
An unmapped page returns ENOMEM. Anonymous pages, private snapshots,
memfds and named memory have no disk work. Driver mapping areas are
outside this interface. See [locking](locking.md#ordinary-file-mappings)
and `scripts/test_mapped_files.py` for the hosted integration checks.

## Linux anonymous guard pages

MADV_GUARD_INSTALL (102) discards private anonymous pages through
the existing range replacement and retirement path. A guarded
reservation has no frame or translation. Faults and user copies
cannot populate it, even from an adjacent demand-zero batch.
Protection changes update the permissions to use after removal.
Fork copies the reservation. Discard and repeated installation
preserve guards. MADV_GUARD_REMOVE (103) changes guarded pages back
to demand-zero reservations and leaves other pages alone.
Both operations require mapped private anonymous ranges. Locked
ranges and file or shared mappings are outside this implementation.

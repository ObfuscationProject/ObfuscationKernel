# Kernel services for native modules

Native modules (`native-module-loader.md`) call these kernel exports at run
time. They are stage K1 of the GPU plan (`docs/plans/GPU.md`, branch
`docs/graphics-plan`). That plan's Linux kernel-API compatibility layer and
the DRM modules it serves need kernel memory, page runs, kernel mappings,
DMA and contexts that can sleep.

| GPU plan row | Status here | Exports |
| --- | --- | --- |
| 1 Kernel heap | done | `native_module_allocate`, `native_module_free` |
| 2 Pages | done | `native_module_allocate_pages`, `native_module_get_pages`, `native_module_put_pages`, `native_module_page_references`, `native_module_page_of`, `native_module_page_head`, `native_module_physical_address` |
| 6 DMA, identity domain | done | `native_module_dma_map`, `native_module_dma_unmap`, `native_module_dma_sync_for_device`, `native_module_dma_sync_for_cpu`, `native_module_dma_allocate_coherent`, `native_module_dma_free_coherent`, `native_module_dma_coherent` |
| Module-to-module imports | done | `OK_MODULE_REQUIRES` (see `native-module-loader.md`) |
| 3 vmap, `ioremap`, write-combining | done: a kernel window on x86_64, aarch64 and ppc; direct aliases (contiguous arrays only) on the other seven | `native_module_vmap`, `native_module_vunmap`, `native_module_ioremap`, `native_module_iounmap`, `native_module_mapping_grant`, `native_module_kernel_translation` |
| 8 Kernel threads, work queues | done (tasks on CPU 0) | `native_module_task_create`, `_task_wake`, `_task_stop`, `_task_should_stop`, `_task_current`, `_task_yield`, `_may_wait`; `native_module_workqueue_create`, `_workqueue_destroy`, `_queue_work`, `_queue_delayed_work`, `_mod_delayed_work`, `_flush_workqueue`, `_flush_work`, `_cancel_work_sync`, `_cancel_delayed_work`, `_cancel_delayed_work_sync` |
| 9 Timers, `msleep` | done (best effort) | `native_module_timer_arm`, `_timer_cancel`, `_timer_cancel_sync`, `_msleep`, `_usleep_range` |
| 10 Mutexes, wait queues, completions | done | `native_module_wait_event`, `_wake_up`, `_complete`, `_complete_all`, `_wait_for_completion`, `_try_wait_for_completion`, `_mutex_lock`, `_mutex_trylock`, `_mutex_unlock` |
| 11 RCU support | done | `native_module_rcu_read_lock`, `_rcu_read_unlock`, `_synchronize_rcu`, `_call_rcu`, `_rcu_barrier` |
| 13 User copies | done in K2 (`module-files.md`) | `native_module_copy_from_user`, `_copy_to_user`, `_get_user`, `_put_user`, `_user_range`, for the process a module file operation runs for |

The declarations live in `ok/core/module_services.hpp`. The implementation
is `ok::memory::ModuleMemory` (`ok/memory/module_memory.hpp`,
`src/memory/module_memory.cpp`) and `ok::memory::KernelMappings`
(`ok/memory/kernel_mappings.hpp`, `src/memory/kernel_mappings.cpp`), and the
exported wrappers are in `src/core/module_services.cpp`. Each profile's DMA
policy is in `ok/arch/dma.hpp`, its mapping mechanism in
`ok/arch/kernel_mappings.hpp` and `src/arch/kernel_mappings.cpp`.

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

## Row 3: kernel virtual mappings

`native_module_vmap(context, pages, count, attribute)` maps `count` page
frames of allocated kernel RAM (up to 1024, any owner) at one kernel virtual
range in order. `native_module_ioremap(context, physical, size, attribute)`
maps a device range; `uncached` is `ioremap`, `write_combining` is
`ioremap_wc`, `cached` is refused for devices, and a range that overlaps
managed RAM is refused (`invalid_argument`). The address keeps the offset of
`physical` inside its page. Both return a `KernelMapping` with the attribute
the profile `granted`; `native_module_vunmap` and `native_module_iounmap`
take it back. A stale handle, another module's mapping, the wrong kind or a
second unmap is refused without changing anything. Mapping a page takes no
reference on it: the caller keeps it allocated while it is mapped, as with
Linux `vmap`.

There are two kinds of profile (`KernelMappingTraits`, selected at build
time):

| Profile | Translation | cached | write-combining | uncached |
| --- | --- | --- | --- | --- |
| x86_64 | window `0xd0000000`, 64 MiB of global 4 KiB entries under the shared 3..4 GiB directory (`boot_pd_high` entries 128..159) | PAT WB | PAT entry 4, programmed WC on every CPU (`load_cpu`) | PCD\|PWT |
| aarch64 | window `0x80000000`, 64 MiB: a level-2 table at root entry 2, linked into the kernel root and every address space's root; the first mapping turns the kernel's translation on if the native backend has not | Normal WB (MAIR 1) | Normal non-cacheable (MAIR 2, `0x44`) | Device-nGnRE (MAIR 3, `0x04`) |
| ppc | window `0x80000000`: one TLB0 entry per page, page i in set i mod sets and way i / sets, so all 512 stay resident (TLB0 is otherwise unused) | WIMGE 0 | I (cache-inhibited, not guarded, as Linux's `pgprot_noncached_wc`) | I\|G |
| i386 | direct: identity (paging is off in the default lane; with the native backend's paging only the first GiB is reachable) | RAM cached | falls back: RAM cached, devices uncached | MTRR UC |
| arm32 | direct: identity, MMU and caches off | every access is strongly ordered | uncached | uncached |
| rv64, rv32 | direct: identity, M-mode under the PMAs | RAM cached | falls back: RAM cached, devices uncached | PMA I/O |
| loongarch64 | direct: identity in DA mode (CRMD.DATF/DATM = SUC) | uncached | uncached | uncached |
| mips, mips64 | direct: KSEG0/CKSEG0 cached, KSEG1/CKSEG1 uncached; mips64 devices above 512 MiB through XKPHYS CCA 2 | KSEG0 | falls back to uncached (CCA 7 is not used) | KSEG1 |

A window mapping takes a run of window pages plus one unmapped guard page
(first fit), so an overrun faults. A direct profile maps a device range or a
physically contiguous page array to its alias with the closest attribute; a
discontiguous array needs translation and is refused (`unsupported`).

Unmap on a window profile clears the entries, invalidates this CPU's
translations (`invlpg`; `tlbi vaae1is`, which every CPU sees; `tlbwe` with V
clear plus `tlbivax`), then starts a shootdown:

- x86_64 advances a flush generation and sends every other online CPU an
  IPI. Each CPU flushes in `smp::receive_ipi` (`synchronize_kernel_mappings`):
  a CR4.PGE toggle drops every global entry under every PCID. Window entries
  are global and CR4.PGE is on everywhere, so `invlpg` covers every PCID
  locally.
- aarch64's broadcast invalidation needs no IPI; ppc runs one CPU.

The window pages stay reserved (retiring) until every online CPU has flushed
that generation, so a virtual address is never reused while another CPU may
still translate it. `purge` frees the flushed ones on every map and unmap;
`purge(wait)` kicks the late CPUs and waits up to 2 s.

A mapping belongs to its module slot (`NativeModuleInfo::mappings`). A
module that unloads with a live mapping is defunct, like one holding memory.
The `kernel_mappings` lock (rank 69, class A) guards the bitmap and the 128
records; entries are written outside it.

Use [the PCI mapping calls](drivers.md#native-pci-attachment) for BARs.
Generic ioremap refuses PCI apertures and BARs, even for a subpage alias.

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
  smallest page run that holds `size`. The next-fit scan filters candidate
  starts against the mask with the direct-map offset removed. It wraps once
  before failing, without charging rejected candidates. The PCI service can
  own the run through `native_module_pci_allocate_coherent` and retire it
  with the function. The allocator zeroes the run, then writes it back
  and invalidates it whole, so no dirty line can later overwrite what the
  uncached alias or the device writes. It returns the CPU alias, the bus
  address and the head.
- `native_module_dma_free_coherent` checks that the alias and the bus address
  still match the run, and refuses with `busy` while another reference holds
  it.

`native_module_dma_coherent()` reports the profile's coherence;
`native_module_dma_mask(bits)` builds a mask.

## Locking

Rows 1, 2 and 6 add one lock rank, `module_pages` (71, class A, one lock):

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

Row 3, hosted model, `scripts/test_kernel_mappings.py --sanitize`
(scope=model), with a recording window backend and a direct one:

- window allocation with guard pages, scattered and contiguous arrays in
  order, ioremap page offsets, ranges beyond 32 bits and across a page;
- refusals (RAM overlap, empty, wrapping, cached device, oversized, invalid
  attribute, misaligned or unallocated page, foreign slot, forged
  generation, second unmap) leave nothing behind;
- a retiring range is not reused before every CPU flushed it: purge without
  waiting keeps it, a wait that never sees the flush times out, a wait whose
  kicks get it done frees it;
- direct profiles refuse discontiguous arrays and give their aliases;
- record exhaustion and the mapping table of all ten profiles.

A race build (`OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`) has four host CPUs
mapping and unmapping at once; no window page is ever installed twice and
the window returns to empty.

In-guest (scope=hardware), the debug kernel's `module-mappings` test point,
the last one, loads `ok-fixture-mappings` (`tests/kernel/modules/mappings.cpp`,
`mappings_fixture.hpp`). The module maps a scattered pair of pages (window
profiles; refused elsewhere), a contiguous run in all three attributes and a
board register twice (`ioremap`, `ioremap_wc`), checks the bytes through
every alias and checks 14 or 15 refusals. The register is the local APIC
version (x86), the virtio-mmio magic (Arm, RISC-V) or a 16550 scratch
register written through one mapping and read through the other and by the
kernel (LoongArch, Malta, e500). The kernel then checks:

- every kept window page's entry (physical page, attribute; global on x86),
  or the profile's direct alias;
- the granted attributes against the table;
- IA32_PAT on x86_64;
- after the module unmaps: every window page cleared, the window empty after
  the purge, a shootdown counted, every frame back after unload.

It prints `OK_MODULE_MAPPINGS scope=hardware ... translation=window|direct
... wc=... shootdown=ipi|broadcast|local|none ...`; `scripts/qemu_test.py`
requires it on all ten profiles with the expected translation, attributes
and shootdown kind. The debug test runs one CPU, so the x86_64 IPI shootdown
completes at once there; its remote half is the receive path above.

No device performs DMA in the services test. A leaked allocation leading to `defunct`
is covered by the loader's rule, not executed in the guest: it would leave the
slot and the frames behind.

## Rows 8 to 11: blocking kernel contexts

This section is the design the implementation follows (written before it):
`ok/sched/kernel_tasks.hpp` (the template, `BasicKernelTasks`),
`ok/arch/task_switch.hpp` and `src/arch/task_switch.cpp` (the switch per
profile), `src/core/module_tasks.cpp` (the kernel's instance, the glue that
charges tasks and work queues to the module, the loop hooks of
`ok/sched/kernel_task_loop.hpp` and the exports).

### What the kernel has

Every CPU runs one kernel loop on one stack: CPU 0's `desktop_loop`
(`src/core/kernel_main.cpp`) and each secondary CPU's
`ok_smp_secondary_main` (`src/smp/bringup.cpp`). User threads run from the
loop through `enter_user`, which returns to the same stack on a trap, and a
system call that cannot finish parks its thread and returns to the loop
(`scheduler.md`). Kernel code runs with interrupts masked except in the idle
waits and the serve points (`interrupts.md`), so nothing preempts it. The
scheduler's `kernel_thread` records are bookkeeping for CPU accounting; none
has a stack or can sleep.

### Kernel tasks

A blocking context needs its own stack. A **kernel task**
(`ok::sched::KernelTask`, `ok/sched/kernel_tasks.hpp`) is a stack and a saved
context that the loop switches to and that switches back when it blocks,
yields or exits:

- Module-owned. A module creates it with its context; the record comes from
  the module's heap and the stack (16 KiB, a 4-page run) from its page
  account, so a task that is never stopped keeps the module's accounts above
  zero and the loader's defunct rule covers it.
- Cooperative. A task runs until it blocks, yields (`cond_resched`) or
  returns; interrupts stay masked as in all kernel code, so no interrupt
  ever runs on a task stack and nothing preempts a task. A task that loops
  without blocking stalls its CPU, as a Linux kernel thread does without
  preemption. A stack canary at the stack's bottom is checked at every
  switch.
- One task CPU in K1. Tasks run on CPU 0 (`interrupt::event_consumer`),
  after the bottom halves (`run_kernel_tasks`). Boot and forced BKL
  dispatch can run the loop under the kernel lock. The task CPU is a constant of the template
  (`task_cpu`); a runner per CPU is later work that changes no caller. Wakes may come from any CPU (a bottom half, another
  task, a timer) and are SMP-safe: a wake from another CPU sends CPU 0 an
  IPI, which ends its idle wait.
- Stop publishes an atomic request for the running task to poll or observe
  in an interruptible wait. CPU 0 publishes exit under `module_tasks` after
  switching off the stack and checking its canary. The final wake uses the
  scheduler's exit queue, so the joining CPU can free the record as soon as
  it observes exit. Stopping a task before its first wake skips the entry
  and returns `-4`.
- The switch is a per-profile assembly routine (`src/arch/task_switch.cpp`)
  that saves the callee-saved registers of the profile's ABI on the stack,
  including the callee-saved floating-point registers on the hard-float
  ABIs (rv64, rv32, loongarch64, mips, mips64), and swaps stack pointers. It
  is selected at build time through the `TaskSwitch` concept; the hosted
  model uses `ucontext` behind the same concept.

The run policy is a concept as well (`TaskRunPolicy`: push, pop, empty);
the kernel instantiates `BasicKernelTasks<FifoTaskPolicy, arch switch,
kernel clock, shared RCU domain>` and the hosted model its own clock, switch
and domain. There is no virtual interface.

### Contexts that may wait

| Caller | A wait |
| --- | --- |
| A kernel task | blocks: the task switches back to the loop and a wake makes it ready again |
| CPU 0 outside a task (module `init`, the debug test points, a module call under the kernel lock) | drives: it runs CPU 0's due timers, ready tasks and RCU work until the condition holds or the timeout passes |
| Another CPU outside a task, without the BKL | Serves its own interrupts and rechecks while CPU 0 runs tasks |
| A secondary holding the BKL, an RCU reader or a lock-debug class A holder | Returns `denied` before trying to wait |
| A timer or RCU callback, or code inside a driven step | refused (`denied`): atomic context |

Use `native_module_may_wait()` to choose an unlocked path. A secondary
holding the BKL could prevent CPU 0 from reaching the dispatcher. The
service leaves the caller's lock in place. A nonblocking try can still
succeed.

Driving keeps `init` able to wait for a work item, a firmware load or a
grace period, as Linux probe code does. The driver must hold no spin lock
a task needs; the kernel lock is held by the module loader, so a task must
not call exports that take the kernel lock (none of the services below do).

### Wait queues, timeouts and interruption

Outside a task the caller samples a shared event sequence before checking
the condition. Even a wake on an empty queue advances it. CPU 0 runs
ready work, checks RCU and includes the next module timer in the wait.
An earlier module timer signals progress. With the native runtime active,
CPU 0 also opens its idle window before sampling the scheduler head and
takes the earlier limit. A new earlier scheduler deadline cancels the
window and kicks a remote owner. CPU 0 services due tickets and process
timers before sleeping again. If the service locks are busy it retries
without sleeping past a due head. Any caller driving a grace period keeps
checking it because a quiescent report need not wake the CPU.
Callers serve the controller and drain IRQs on return, then retry the
predicate. Interruptible waits recheck signals and exits within
1 ms because those need not wake the module queue. If halt admission is
unavailable, the caller keeps serving local interrupts.

A wait queue is a spin-locked list of waiters. A wait evaluates its
condition after it enqueued itself, so a wake between the check and the
block is never lost: the waker sets the task's `wake_pending` when the task
has not switched out yet, and the task then does not block. Waits return
`success`, `timed_out` or `interrupted`. A timed wait arms the task's own
timer; an interruptible wait ends when the task is asked to stop
(`native_module_task_stop`), the only interruption a kernel task has. Outside
a task, an interruptible wait ends when the platform reports that the user
thread whose module file call the CPU runs must take a signal or exit
(`TaskPlatform::interrupted`, K2; `module-files.md` "Signals"); the
condition is checked first on every pass, so a wake that lands with the
signal wins and an interrupted wait consumes nothing.

Mutexes are sleeping locks. The wait queue lock protects every owner check
and change, including the recursive lock check (`busy`). Unlock clears the
owner and wakes the first queued task to retry. A new caller or a non-task
context polling on a CPU can acquire the mutex before that task runs.
Only queued tasks have FIFO wake order. Acquisition order is unspecified
and starvation is possible. An interrupted lock attempt leaves ownership
unchanged.

Completions are a count and a wait queue
(`complete`, `complete_all`, waits with timeouts). `ww_mutex` is written in
the OS layer on these.

### Timers and sleeping

One-shot timers keep an absolute monotonic deadline in a list sorted by
deadline under the `module_timers` lock. CPU 0 runs due callbacks in atomic
context at its next timer pass, either from the kernel loop or while
driving a wait. The loop reads the head deadline under the same lock,
including the timers of sleeping tasks and delayed work. Publishing a new
head ends a retained syscall turn. An earlier head also cancels CPU 0's
idle window. Both the [idle timer](interrupts.md) and the
[syscall turn](scheduler.md#bounded-return) use the earliest of
this head and the scheduler and network deadlines.

The deadline is the earliest callback time. There is no upper bound on
lateness. Storage housekeeping runs before the timer pass. A stalled
flush can delay timers and user dispatch even if the driver drains device
interrupts while waiting. Delayed work and sleeps share this limitation.
`msleep` and `usleep_range` are timed waits on no condition.
`usleep_range` uses its minimum as the requested delay.
`cancel` reports whether the timer was pending; `cancel_sync` also waits for
a running callback.

### Work queues

A work queue owns worker tasks: one for an ordered queue (items run one at a
time in queueing order), up to `max_active` for an unbound one (items may
run concurrently at their blocking points). A work item is pending from
queueing until a worker takes it; queueing a pending item does nothing.
The item may queue itself again while it runs, on the same queue or another
one, but it never runs twice at once: an unbound queue passes over an item
that still runs, an ordered queue waits for it.

Every submission has a serial that is never used again, and ends when its
function returned or when it was removed. The kernel follows submissions in
records of its own under the work lock: `WorkRun` for a function that runs,
`WorkWait` for a caller that waits, both by serial. It does not look at an
item once its function started, so the function may free the item, also while
others flush or cancel it, or use the storage for a new one. A new item
(`WorkItem{}`) has serial 0 and is not taken for the old one. Initialize the
storage of a live item again only while it is idle.

`flush_work` waits for what the item had when it was called: the run in
progress and the pending submission, also when someone cancels the pending one
meanwhile. It does not wait for a submission made later. `flush_workqueue` waits until everything
queued before has run or was removed.
`cancel_work_sync` removes a pending item, waits for a running one, and
refuses to queue the item until it returns: the caller may then free it. Its
result says whether the item was pending, also when it had to wait as well.
A function gets `invalid_argument` when it would wait for its own return: a
cancel or flush of its own item, a flush or destroy of its own queue or of a
queue that lists its item for the next run, or a flush of an item an ordered
queue holds behind that one. Circles that
close later are not detected: two functions that wait for each other, or a
function that flushes delayed work whose timer still runs, when its own item
gets on the same ordered queue ahead of that work, by a caller or by a timer.
A producer
whose item is refused sees the same `false` as for a pending item. Delayed
work needs `cancel_delayed_work_sync`, which covers the timer too.

Delayed work uses a timer to queue the item on a queue owned by the same
module. The queue counts the items whose timer still has to use it.
Destroying a queue is refused with `busy` while that count is not zero, and
the queue stays as it was: the module cancels its delayed work first. An exit
function that returns this failure leaves the module live, and the unload can
be tried again; one that ignores it leaves the module defunct. Otherwise the queue closes and drains. Until everything queued before
the call has run, its own work functions may still queue items on it, but arm
no delayed work; everyone else gets `false`, and so does the item whose
function called destroy. Then the workers stop. Calls
that found the queue earlier (a flush on another CPU) are counted in `users`,
and the memory is freed after the last one returned. `mod_delayed_work` for a
queue that takes nothing returns `false` and leaves the item as it was.

Creation checks wait admission before allocating.
If construction fails, it unregisters never-started workers without waiting
before freeing their stacks, records and queue.

### RCU

The module exports use the [kernel RCU domain](rcu.md). Read locks nest
on one CPU. A failed void lock acquisition traps, including on overflow.
A block or yield in a reader is refused and counted.
`native_module_synchronize_rcu` waits for a full period. A request made
during a period needs the next one. User and idle intervals can cover
several periods, and a leaving CPU participates through its final report.

`native_module_call_rcu` validates the module context and tags the head
with the owner's slot. CPU 0 runs callbacks in FIFO order in atomic
context. A callback may requeue its head or free it. The loader counts
queued, ready and executing callbacks. `native_module_rcu_barrier` waits
for every callback submitted before its captured boundary to return.
The module must stop producers and requeues before its last barrier.
Task and work queue creation, timer arms, delayed work and RCU submissions
share a generation check under the work queue registry lock. Each submission
counts until it finishes, including the interval before taking the timer
or RCU lock. A failed exit keeps admission open. Failed initialization or
successful exit closes it before checking for producers, tasks, timers
and callbacks. Any of these keeps destructors from running. Cancellation
and draining remain available during exit.

### Locks

New ranks, all class A, never held across a switch: `module_rcu` (49),
`module_workqueue` (51), `module_wait` (53, every wait queue, completion and
mutex), `module_tasks` (55, task states, ready queue and module admission) and
`module_timers` (57). A wake takes `module_wait` then `module_tasks`;
callbacks run with no lock held; IPIs are sent after the locks are dropped.

### Evidence

Hosted model, `scripts/test_kernel_tasks.py --sanitize` (scope=model): the
template on `ucontext` stacks behind `TaskSwitch` and the host clock behind
`TaskPlatform`, with the main thread as CPU 0 outside any task:

- start, a task stopped before it ran (-4), a wake without the condition
  (the task sleeps again), timed waits (at least the timeout),
  interruptible waits ended by stop, non-task waits that drive the task CPU;
- non-task waits the platform interrupts (K2): a wait queue whose signal
  arrives on a later pass, an uninterruptible wait that ignores it, the
  condition winning over a simultaneous signal, a completion an interrupted
  wait leaves for the next one, an interruptible mutex lock that leaves the
  mutex to its holder, a task's wait that ignores the platform; in the race
  build a CPU waiting interruptibly on a completion while another completes
  it 20000 times and a third raises and clears its signal loses no
  completion;
- a mutex two tasks contend for across yields (no lost increment,
  contention counted), non-owner unlock and relock refused, a non-task lock
  that drives the holder, a woken task retrying after repeated acquisitions
  by a newcomer and concurrent owner checks on three model CPUs;
- completions (one wake, complete_all), timeouts;
- timers in deadline order, re-arm, cancel, cancel_sync, a callback's wait
  refused, a 10 ms timer first serviced at 300 ms on a model clock;
- ordered queues in order, cancel of a pending item, an unbound queue whose
  two items overlap, an item that queues itself again and is cancelled, one
  that moves between queues while it runs, one that frees itself, delayed
  work after its delay, cancel and modify, a stop that is refused under
  delayed work and one that drains a chain, queues another CPU destroys;
- work items at random on four CPUs, on an ordered and an unbound queue in a
  module that unloads: one call at a time against a prediction of every item,
  then from three threads while items and timers run on CPU 0 (`--tsan` runs
  this under the thread sanitizer);
- 1500 short random runs in which tasks and the work functions themselves
  flush, cancel and destroy, on two queues with one to three workers, while
  functions free their item or make a new one in its place. Every wait is
  compared with the submissions it had to cover, and at the end of each run
  nothing but an idle worker may be asleep;
- RCU callbacks after a period, barriers, synchronize in and outside a task,
  a second online CPU that holds a period open until it reports or idles, a
  read-side section that refuses to block.

The race build (`OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`) runs CPU 0's loop on
one host thread and three more CPUs that complete what a task waits for,
contend for its mutex and read an object the task replaces, poisons and
frees after each `synchronize_rcu` (AddressSanitizer would see a late read);
no reader saw a poisoned object and no increment was lost.

In-guest (scope=hardware), the debug kernel's `module-tasks` test point
loads `ok-fixture-tasks` (`tests/kernel/modules/tasks.cpp`,
`tasks_fixture.hpp`) and calls it on CPU 0 outside any task, so the module's
waits drive its tasks through the profile's switch. Nine tasks sleep, wait
with a timeout, wait interruptibly until stopped, contend for a mutex across
50 yields each, wait on a completion, run ordered and unbound work items and
synchronize RCU; a timer fires and a cancelled one does not; delayed work
runs after 30 ms and a cancelled item never runs; a callback's wait and a
read-side wait are refused; nine more refusals. The kernel checks results,
lower bounds on every sleep and timeout, at least 100 task switches, three
grace periods, intact stack canaries, empty accounts, timers and callbacks,
and every frame back after unload. It prints `OK_MODULE_TASKS
scope=hardware ...`; `scripts/qemu_test.py` requires it on all ten
profiles.

### Row 13: user copies move to K2

(Done in K2: `module-files.md`. The calling process is the `ModuleCall` each
module file operation receives.)

Module code runs only from the loader (`init`, `exit`, at boot or from
`load_module`), from published device interfaces called by the kernel,
from interrupt bottom halves and, with this stage, from its own tasks. None
of these runs on behalf of a user process with a user pointer to copy: the
first such caller is K2's character-device `ioctl`/`read`/`write`, which
also decides how the calling address space is named (the kernel's copies
take one, `ok/user/uaccess.hpp`) and how a fault becomes `-EFAULT` across
the module boundary. Exporting copies now would need an address-space handle
in the module ABI with no caller to test it in a guest, so row 13 moves to
K2 with the calls that supply the process.

## Not yet

- **Row 3 on the direct profiles.** arm32 (MMU off), rv64 and rv32
  (M-mode), loongarch64 (DA mode), mips and mips64 (unmapped segments) and
  i386 in its default lane map only contiguous page arrays. A discontiguous
  vmap there needs a kernel translation of their own: the MMU on for the
  arm32 kernel, PG mode with a PLV0 refill on LoongArch, a kernel refill
  path for KSEG2/CKSEG2 on MIPS, MPRV or S-mode on RISC-V. Larger windows
  (ppc beyond TLB0, x86_64 and aarch64 beyond 64 MiB, 2 MiB entries for big
  BARs) are later work too.
- **Rows 8 to 11, later.** Tasks run on CPU 0 only; a runner per CPU is
  scalability work, not needed for correctness. PC one-shots include
  the next module and storage deadlines. Waits from interrupt bottom halves are not
  detected (they would drive like other non-task contexts on CPU 0; Linux
  forbids them). A kernel task's interruptible wait ends only on a stop
  request; signals end the waits of module file calls (K2). Task stacks have a canary,
  not a guard page (the x86_64 and aarch64 windows could map one later).
- Per-device IOMMU domains and bounce buffers (K5).

#pragma once

// Kernel services for native modules, GPU plan stage K1
// (docs/modules/module-services.md). Every call here is a kernel export
// (src/core/module_exports.cpp) and may be made from any CPU while the module
// is loaded. Calls that charge memory take the module's own context (the one
// its init received); the kernel accounts the memory to that module, and a
// module that unloads holding any of it is never released (defunct).
//
//   row 1  kernel heap: native_module_allocate / native_module_free
//   row 2  page runs:   native_module_allocate_pages, get/put, references,
//                       page_of, physical_address
//   row 3  kernel virtual mappings: vmap of page arrays, ioremap of device
//                       ranges (uncached or write-combining), unmap
//   row 6  DMA, identity domain: map, unmap, sync for device and CPU,
//                       coherent allocations
//   rows 8-11  blocking contexts: kernel tasks, wait queues, completions,
//                       mutexes, timers and sleeps, work queues, RCU
//                       (ok/sched/kernel_tasks.hpp)
//   rows 12-14, 16 (GPU plan K2) module files: character devices, user
//                       copies, anonymous files, sysfs (ok/core/module_files.hpp)

#include "ok/core/module_abi.hpp"
#include "ok/core/module_files.hpp"
#include "ok/memory/kernel_mappings.hpp"
#include "ok/memory/module_memory.hpp"
#include "ok/sched/kernel_tasks.hpp"

namespace ok
{

using memory::AllocationContext;
using memory::DmaCoherentBuffer;
using memory::DmaDirection;
using memory::KernelMapping;
using memory::MappingAttribute;
using memory::MappingKind;
using sched::Completion;
using sched::DelayedWork;
using sched::KernelMutex;
using sched::KernelTask;
using sched::KernelTaskEntry;
using sched::KernelTimer;
using sched::ModuleWorkQueue;
using sched::RcuHead;
using sched::TaskWaitQueue;
using sched::WaitCondition;
using sched::WaitMode;
using sched::WorkItem;
using sched::WorkQueueKind;

// ---- Row 1: kernel heap ----------------------------------------------------

// A zero-filled kernel object of `size` bytes, aligned to its slab class (a
// page above 1 KiB), charged to the module. `context` is kernel or atomic
// (atomic may use the kernel's frame reserve); nothing waits yet.
Result<void*> native_module_allocate(
    const NativeModuleContext& context,
    usize size,
    AllocationContext allocation = AllocationContext::kernel
);
// Releases an object of this module with the size it was allocated with.
Status native_module_free(const NativeModuleContext& context, void* object, usize size);

// ---- Row 2: page runs -------------------------------------------------------

inline constexpr usize native_module_max_page_order = memory::module_page_max_order;

// A zero-filled run of 2^order frames, physically contiguous and aligned to
// its size, holding one reference. The handle names the head frame;
// `address` is its kernel (direct-map) address.
Result<memory::PhysicalFrame> native_module_allocate_pages(
    const NativeModuleContext& context,
    usize order,
    AllocationContext allocation = AllocationContext::kernel
);
// Take or drop a reference on a run's head. Any module may hold one; the last
// drop frees the run and uncharges the module that allocated it.
Status native_module_get_pages(const memory::PhysicalFrame& head);
Status native_module_put_pages(const memory::PhysicalFrame& head);
[[nodiscard]] Result<u32> native_module_page_references(const memory::PhysicalFrame& head);
// The module page frame (head or tail) holding a kernel address.
[[nodiscard]] Result<memory::PhysicalFrame> native_module_page_of(uptr address);
// The head of the run a module page frame belongs to.
[[nodiscard]] Result<memory::PhysicalFrame> native_module_page_head(const memory::PhysicalFrame& page);
// CPU physical address of an allocated range of kernel RAM (any owner).
[[nodiscard]] Result<u64> native_module_physical_address(uptr address, usize size);

// ---- Row 3: kernel virtual mappings ----------------------------------------

// vmap: `count` page frames of allocated kernel RAM (any owner; the caller
// keeps them allocated while mapped) at one kernel virtual range, in order.
// On a profile without kernel translation only a physically contiguous array
// maps (to its direct alias); a discontiguous one is refused (unsupported).
// `granted` reports the attribute the profile gave.
Result<KernelMapping> native_module_vmap(
    const NativeModuleContext& context,
    const memory::PhysicalFrame* pages,
    usize count,
    MappingAttribute attribute = MappingAttribute::cached
);
Status native_module_vunmap(const NativeModuleContext& context, const KernelMapping& mapping);
// ioremap (uncached) and ioremap_wc (write_combining) of a device range that
// does not overlap managed RAM. The address keeps the offset of `physical`
// inside its page.
Result<KernelMapping> native_module_ioremap(
    const NativeModuleContext& context,
    u64 physical,
    usize size,
    MappingAttribute attribute = MappingAttribute::uncached
);
Status native_module_iounmap(const NativeModuleContext& context, const KernelMapping& mapping);
// The attribute this profile gives a request of `kind`
// (ok/arch/kernel_mappings.hpp): write-combining falls back where the
// profile cannot express it.
[[nodiscard]] MappingAttribute native_module_mapping_grant(MappingAttribute requested, MappingKind kind);
// Whether this profile maps through a kernel window (any page array maps).
[[nodiscard]] bool native_module_kernel_translation();

// ---- Row 6: DMA through an identity domain ---------------------------------

// Bus address = physical address. A range must be allocated kernel RAM and
// lie at or below `mask` (no bounce buffers, no IOMMU yet). On a non-coherent
// profile map/unmap and the syncs perform the data-cache work for
// `direction`; on a coherent one they order memory accesses only.
[[nodiscard]] Result<u64> native_module_dma_map(uptr address, usize size, DmaDirection direction, u64 mask);
Status native_module_dma_unmap(u64 bus, usize size, DmaDirection direction);
Status native_module_dma_sync_for_device(u64 bus, usize size, DmaDirection direction);
Status native_module_dma_sync_for_cpu(u64 bus, usize size, DmaDirection direction);
// A zeroed buffer of at least `size` bytes the CPU and the device share
// without cache work (an uncached alias on non-coherent profiles), charged to
// the module as a page run.
Result<DmaCoherentBuffer> native_module_dma_allocate_coherent(const NativeModuleContext& context, usize size, u64 mask);
Status native_module_dma_free_coherent(const DmaCoherentBuffer& buffer);
// Whether devices on this profile snoop the CPU caches.
[[nodiscard]] bool native_module_dma_coherent();

// The mask of a device that addresses `bits` bits.
[[nodiscard]] constexpr u64 native_module_dma_mask(unsigned bits)
{
    return bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1;
}

// ---- Rows 8 to 11: blocking contexts ----------------------------------------
//
// Waits block a kernel task, drive CPU 0's tasks and timers outside a task
// on CPU 0, and spin elsewhere. Readers, callbacks and secondary CPUs
// holding the BKL are denied. A timeout reports would_block, an interruptible wait
// ended by a stop request interrupted (docs/modules/module-services.md).

// Row 8: kernel tasks. A created task runs after native_module_task_wake;
// native_module_task_stop asks it to stop, wakes it, waits for its entry to
// return, frees it and returns the entry's result (-4 for a task that never
// ran). A task's record and 16 KiB stack are charged to the module.
Result<KernelTask*> native_module_task_create(
    const NativeModuleContext& context,
    KernelTaskEntry entry,
    void* argument,
    std::string_view name
);
Status native_module_task_wake(KernelTask* task);
Result<int> native_module_task_stop(const NativeModuleContext& context, KernelTask* task);
[[nodiscard]] bool native_module_task_should_stop();
[[nodiscard]] KernelTask* native_module_task_current();
// Lets every other ready task run once (cond_resched).
void native_module_task_yield();
// Whether the caller may wait (false in timer and RCU callbacks).
[[nodiscard]] bool native_module_may_wait();

// Row 8: work queues. An ordered queue has one worker; an unbound queue up
// to `max_active` (at most 8). Destroying drains the queue and stops its
// workers.
Result<ModuleWorkQueue*> native_module_workqueue_create(
    const NativeModuleContext& context,
    std::string_view name,
    WorkQueueKind kind,
    usize max_active
);
// Drains the queue, stops its workers and frees it. busy, with the queue left
// open, while delayed work still has to be queued on it: cancel that first.
Status native_module_workqueue_destroy(const NativeModuleContext& context, ModuleWorkQueue* queue);
// False when the item was pending already or admission is closed.
bool native_module_queue_work(ModuleWorkQueue* queue, WorkItem& item);
// Delayed work and its queue must belong to the same module.
bool native_module_queue_delayed_work(
    const NativeModuleContext& context,
    ModuleWorkQueue* queue,
    DelayedWork& work,
    u64 delay_ns
);
// True when pending delayed work was re-armed. False when it was queued as
// above, and also when admission is closed or the owner differs: work already
// pending then keeps its old deadline.
bool native_module_mod_delayed_work(
    const NativeModuleContext& context,
    ModuleWorkQueue* queue,
    DelayedWork& work,
    u64 delay_ns
);
// Flushes, a synchronous cancel and a destroy return invalid_argument inside a
// work function they would wait for.
Status native_module_flush_workqueue(ModuleWorkQueue* queue);
// Waits for the item's run in progress and its pending submission, not for
// later ones; true when there was one.
Result<bool> native_module_flush_work(WorkItem& item);
// Removes a pending item and waits for a running one, in either order and
// also when the running function queued the item again; nothing can queue it
// until the call returns. True when it was pending. Delayed work needs
// native_module_cancel_delayed_work_sync.
Result<bool> native_module_cancel_work_sync(WorkItem& item);
bool native_module_cancel_delayed_work(DelayedWork& work);
Result<bool> native_module_cancel_delayed_work_sync(DelayedWork& work);

// Row 9: one-shot timers and sleeps. `deadline_ns` is absolute monotonic
// time (arch::monotonic_nanoseconds). CPU 0 runs due callbacks in atomic
// context at the next timer pass. There is no bound on lateness.
// True on re-arm. Closed owners leave it unchanged.
bool native_module_timer_arm(const NativeModuleContext& context, KernelTimer& timer, u64 deadline_ns);
// True when it was armed and will not run now; _sync also waits for a
// running callback.
bool native_module_timer_cancel(KernelTimer& timer);
Result<bool> native_module_timer_cancel_sync(KernelTimer& timer);
Status native_module_msleep(u64 milliseconds);
// Sleeps at least `min_us` (the upper bound is a hint).
Status native_module_usleep_range(u64 min_us, u64 max_us);

// Row 10: sleeping synchronization.
Status native_module_wait_event(
    TaskWaitQueue& queue,
    WaitCondition condition,
    void* data,
    WaitMode mode,
    u64 timeout_ns = sched::wait_forever
);
// Wakes up to `count` waiting tasks (0: all); returns how many.
usize native_module_wake_up(TaskWaitQueue& queue, usize count = 0);
void native_module_complete(Completion& completion);
void native_module_complete_all(Completion& completion);
Status native_module_wait_for_completion(
    Completion& completion,
    WaitMode mode = WaitMode::uninterruptible,
    u64 timeout_ns = sched::wait_forever
);
bool native_module_try_wait_for_completion(Completion& completion);
// Unlock wakes the first queued task to retry. Acquisition order is unspecified.
Status native_module_mutex_lock(KernelMutex& mutex, WaitMode mode = WaitMode::uninterruptible);
bool native_module_mutex_trylock(KernelMutex& mutex);
Status native_module_mutex_unlock(KernelMutex& mutex);

// Row 11: RCU. A read lock must succeed or trap. Stop all producers
// and complete a barrier before returning success from exit.
void native_module_rcu_read_lock();
void native_module_rcu_read_unlock();
Status native_module_synchronize_rcu();
void native_module_call_rcu(const NativeModuleContext& context, RcuHead& head, void (*function)(RcuHead*));
Status native_module_rcu_barrier();

} // namespace ok

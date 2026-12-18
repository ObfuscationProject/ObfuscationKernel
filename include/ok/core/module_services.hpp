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
//   row 6  DMA, identity domain: map, unmap, sync for device and CPU,
//                       coherent allocations

#include "ok/core/module_abi.hpp"
#include "ok/memory/module_memory.hpp"

namespace ok
{

using memory::AllocationContext;
using memory::DmaCoherentBuffer;
using memory::DmaDirection;

// ---- Row 1: kernel heap ----------------------------------------------------

// A zero-filled kernel object of `size` bytes, aligned to its slab class (a
// page above 1 KiB), charged to the module. `context` is kernel or atomic
// (atomic may use the kernel's frame reserve); nothing waits yet.
Result<void *> native_module_allocate(const NativeModuleContext &context, usize size,
                                      AllocationContext allocation = AllocationContext::kernel);
// Releases an object of this module with the size it was allocated with.
Status native_module_free(const NativeModuleContext &context, void *object, usize size);

// ---- Row 2: page runs -------------------------------------------------------

inline constexpr usize native_module_max_page_order = memory::module_page_max_order;

// A zero-filled run of 2^order frames, physically contiguous and aligned to
// its size, holding one reference. The handle names the head frame;
// `address` is its kernel (direct-map) address.
Result<memory::PhysicalFrame> native_module_allocate_pages(const NativeModuleContext &context, usize order,
                                                           AllocationContext allocation = AllocationContext::kernel);
// Take or drop a reference on a run's head. Any module may hold one; the last
// drop frees the run and uncharges the module that allocated it.
Status native_module_get_pages(const memory::PhysicalFrame &head);
Status native_module_put_pages(const memory::PhysicalFrame &head);
[[nodiscard]] Result<u32> native_module_page_references(const memory::PhysicalFrame &head);
// The module page frame (head or tail) holding a kernel address.
[[nodiscard]] Result<memory::PhysicalFrame> native_module_page_of(uptr address);
// The head of the run a module page frame belongs to.
[[nodiscard]] Result<memory::PhysicalFrame> native_module_page_head(const memory::PhysicalFrame &page);
// CPU physical address of an allocated range of kernel RAM (any owner).
[[nodiscard]] Result<u64> native_module_physical_address(uptr address, usize size);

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
Result<DmaCoherentBuffer> native_module_dma_allocate_coherent(const NativeModuleContext &context, usize size,
                                                              u64 mask);
Status native_module_dma_free_coherent(const DmaCoherentBuffer &buffer);
// Whether devices on this profile snoop the CPU caches.
[[nodiscard]] bool native_module_dma_coherent();

// The mask of a device that addresses `bits` bits.
[[nodiscard]] constexpr u64 native_module_dma_mask(unsigned bits)
{
    return bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1;
}

} // namespace ok

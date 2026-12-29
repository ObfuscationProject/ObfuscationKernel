#pragma once

#include "ok/memory/memory.hpp"

namespace ok::fs
{

struct PageCacheAccounting
{
    usize pages{};
    usize uptodate{};
    usize dirty{};
    usize pinned{};
    usize index_capacity{};
};

// Page-sized contents of one file, owned by its VFS node. Pages are frames of
// kind `page_cache` from the kernel allocator, charged to the cache's page
// account; the sorted page index lives in kernel objects charged to the same
// owner in bytes. Per-page state is the frame's PageDescriptor: `flags` holds
// uptodate/dirty/submitted, `pins` counts mappings and in-flight I/O.
//
// This is the skeleton later shared file mappings and storage write-back build
// on: it never reads or writes the backing store itself. A page is created
// zeroed and not uptodate; the filesystem fills it and marks it uptodate, a
// writer marks it dirty, write-back walks next_dirty() and marks it clean.
// Pinned pages are never evicted, truncated or released. A concurrent
// provider holds off reclaim while it uses a cache. Serialized models
// must pin an entry to keep it across another allocation.
class FilePageCache final : private memory::FrameAllocator::Cache
{
public:
    FilePageCache() = default;
    ~FilePageCache();

    // Binds the allocators; the page account limits the cache's frames.
    Status bind(memory::MemoryManager& memory, memory::ChargeAccount& pages, const bool* provider_busy = nullptr);

    [[nodiscard]] bool bound() const
    {
        return memory_ != nullptr;
    }

    Result<memory::PhysicalFrame> lookup(u64 index) const;
    // Existing page or a new zeroed one that is not uptodate.
    Result<memory::PhysicalFrame> obtain(
        u64 index,
        memory::AllocationContext context = memory::AllocationContext::kernel
    );
    // Discard a failed fill without disturbing other clean pages.
    Status discard_fill(u64 index);
    Status mark_uptodate(u64 index);
    Status mark_dirty(u64 index);
    // A successful submission keeps the page dirty until the checkpoint.
    Status mark_submitted(u64 index, u8 mask = 15);
    [[nodiscard]] u8 submitted_blocks(u64 index) const;
    [[nodiscard]] bool submitted(u64 index) const;
    Status mark_clean(u64 index);
    [[nodiscard]] Result<u64> next_dirty(u64 from) const;
    Status pin(u64 index);
    Status unpin(u64 index);

    // Releases every unpinned clean page; returns how many were released.
    Result<usize> evict_clean();
    // Discards pages at or past `first` (file shrink); pinned pages make it busy.
    Status truncate(u64 first);
    // Node retirement: refuses while any page is pinned or dirty.
    Status clear();

    [[nodiscard]] PageCacheAccounting accounting() const;

private:
    friend class Ext4FileSystem;
    // The provider excludes eviction and changes to the index during a range copy.
    bool read_resident(usize offset, std::span<std::byte> out) const;
    Result<usize> overwrite_resident(usize offset, std::span<const std::byte> in);
    Result<bool> dirty_frame(const memory::PhysicalFrame& frame);
    Result<usize> evict_batch(usize limit, bool age);

    struct Entry
    {
        u64 index{};
        memory::PhysicalFrame frame{};
    };

    static constexpr u8 uptodate_flag = 1, dirty_flag = 2, submitted_flag = 0x3c, recent_flag = 0x40;

    [[nodiscard]] usize position(u64 index) const;
    [[nodiscard]] memory::PageDescriptor* state(u64 index) const;
    Status grow(memory::AllocationContext context);
    Status remove_at(usize position);

    memory::MemoryManager* memory_{};
    memory::ChargeAccount* pages_{};
    memory::ChargeAccount objects_{};
    Entry* entries_{};
    usize count_{};
    usize capacity_{};
};

// The allocator a storage provider may use for its file pages. The kernel
// registers its memory manager before the distribution mounts its root
// (ok_boot_filesystem); null means no binding is offered.
void set_storage_page_memory(memory::MemoryManager* memory);
[[nodiscard]] memory::MemoryManager* storage_page_memory();

// Periodic work of the storage provider (the durable ext4 root commits an
// idle batch by age and writes dirty pages home). The kernel main
// loop starts one age check per interval. Pending checkpoints poll on each
// pass. Joining someone else's checkpoint retries the hook on completion.
// A failing hook is reported once (returned)
// and dropped: the provider has quarantined itself and its next caller sees
// the error too. Registration and calls are serialized by the main loop.
using StorageHousekeeping = Status (*)(void* context, u64 now_ns);
inline constexpr u64 storage_housekeeping_interval_ns = 1'000'000'000u;
void set_storage_housekeeping(StorageHousekeeping hook, void* context);
// Additional mounts have independent deadlines and pending checkpoints.
[[nodiscard]] Status add_storage_housekeeping(StorageHousekeeping hook, void* context);
[[nodiscard]] Status run_storage_housekeeping(u64 now_ns);
// Committed shutdown only. Stop age checks and finish the current checkpoint.
[[nodiscard]] Status stop_storage_housekeeping();

} // namespace ok::fs

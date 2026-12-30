#pragma once

#include "ok/core/concepts.hpp"
#include "ok/core/types.hpp"
#include "ok/memory/charges.hpp"
#include "ok/memory/pressure.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>
#include <span>

namespace ok::user::native
{
class NativePagePool;
} // namespace ok::user::native

namespace ok::memory
{

// Region classification shared by memory maps and the frame allocator.
enum class RegionType : u8
{
    usable,
    reserved,
    device_mmio,
    kernel_image,
};

struct MemoryRegion
{
    uptr base{0};
    usize size{0};
    RegionType type{RegionType::reserved};
};

class FrameAllocator;

// `address` is the frame's supervisor direct-map address. It equals the bus
// physical address except on profiles whose kernel runs in a fixed segment
// (MIPS KSEG0), where it is the established segment alias.
struct PhysicalFrame
{
    uptr address{0};
    usize index{0};
    const FrameAllocator* owner{nullptr};
    u64 generation{0};
};

// Per-frame state kept in allocator metadata. `generation` is zero while the
// frame is free. The other fields belong to the frame's current owner and are
// cleared on every allocation; the allocator never interprets them.
struct PageDescriptor
{
    u64 generation{0};
    u32 references{0};
    u16 pins{0};
    u8 kind{0};
    u8 flags{0};
    u64 file_location{0};
};

static_assert(sizeof(PageDescriptor) == 24);

// PageDescriptor::kind values of the owners that share one allocator. An owner
// only interprets descriptors of its own kind.
enum class PageKind : u8
{
    unowned = 0,
    native_user = 1,
    native_object = 2,
    kernel_slab = 3,
    kernel_large = 4,
    page_cache = 5,
    // A native module's page run (ok/memory/module_memory.hpp): flags hold the
    // order and the head bit, pins the owning module slot + 1, and the head's
    // references the run's reference count (under the module_pages lock).
    module_page = 6,
    compressed = 7,
};

// Physical frame ownership over runtime-sized metadata. The caller supplies the
// metadata storage: at boot a range carved from discovered RAM, in models a
// static array. Every check precedes the first metadata write, so a failed
// initialization leaves the previous allocator intact.
//
// Locking: the bitmap, the counts, the generation sequence and each
// descriptor's generation are changed only under `lock_` (rank frame, the
// innermost memory lock), so any CPU may allocate, release or look up a
// handle. A descriptor's other fields belong to the frame's current owner,
// which changes them under its own lock (page_pool, slab, a page cache);
// descriptor() returns the pointer only after checking the exact handle under
// `lock_`. The counts are atomic words other CPUs read without the lock.
// Interrupt top halves never allocate (rank frame is below irq_router).
class FrameAllocator final : private NonCopyable
{
public:
#ifdef OK_HOSTED_LOCK_MODEL
    static inline thread_local usize run_charges{}, run_ranges{};
#endif
    struct FrameRange
    {
        uptr base{0};
        usize first_index{0};
        usize count{0};
    };

    // Storage for `frames` descriptors in `ranges` ranges, with alignment slack.
    [[nodiscard]] static constexpr usize metadata_bytes_for(usize frames, usize ranges)
    {
        return (frames + 63) / 64 * sizeof(u64) + frames * sizeof(PageDescriptor) + ranges * sizeof(FrameRange)
               + metadata_alignment - 1;
    }

    static constexpr usize metadata_alignment = 8;
    // Exact storage requirement of a region set; fails like initialize() would.
    [[nodiscard]] static Result<usize> metadata_bytes(std::span<const MemoryRegion> regions, usize page_size);

    Status initialize(std::span<const MemoryRegion> regions, usize page_size, std::span<std::byte> metadata);
    Result<PhysicalFrame> allocate();
    Result<PhysicalFrame> allocate(ChargeAccount& account, usize reserve = 0);
    // Next-fit contiguous frames inside one range. Returns the run head; the
    // others are the next indices (handle_at). Release them together. A
    // nonzero power-of-two `alignment` also aligns the first frame's address.
    Result<PhysicalFrame> allocate_contiguous(
        usize count,
        ChargeAccount& account,
        usize alignment = 0,
        usize reserve = 0,
        uptr maximum_start = ~uptr{0}
    );
    Status release_contiguous(PhysicalFrame first, usize count, ChargeAccount& account);
    Status release(PhysicalFrame frame);
    Status release(PhysicalFrame frame, ChargeAccount& account);

    // Registered caches outlive their links. A provider excludes reclaim
    // across its operation, including any raw pointers it borrows.
    struct Cache : private NonCopyable
    {
        Cache* next{};
        Cache** previous{};
        usize (*evict)(Cache&){};
        const bool* busy{};
        bool requested{};
        usize goal{};
        bool second_chance{};
    };

    PressureCounters counters{};

    [[nodiscard]] usize available() const
    {
        const Guard guard(lock_);
        return free_frames() - promised_;
    }

    bool trim_clean(usize goal)
    {
        return reclaim_clean(goal);
    }

    void register_cache(Cache& cache);
    void unregister_cache(Cache& cache);
    void set_cache_busy(bool& busy, bool value);

    // Descriptor of a live exact handle; null for a foreign, stale or free handle.
    [[nodiscard]] PageDescriptor* descriptor(const PhysicalFrame& frame);
    [[nodiscard]] const PageDescriptor* descriptor(const PhysicalFrame& frame) const;

    // The caller holds the kind owner's lock. The visitor must not wait.
    template <typename Visit>
    Status visit_descriptors(std::span<const PhysicalFrame> frames, Visit visit)
    {
        const Guard guard(lock_);
        // Cache only the address calculation. Each token still needs its own
        // allocator, generation and exact physical address check under lock.
        const FrameRange* range = nullptr;
        for (const auto& frame : frames)
        {
            if (!range || frame.index - range->first_index >= range->count)
            {
#ifdef OK_FRAME_RANGE_SEARCH
                OK_FRAME_RANGE_SEARCH();
#endif
                range = range_for(frame.index);
            }
            if (!range || !current_generation(frame)
                || range->base + (frame.index - range->first_index) * page_size_ != frame.address)
            {
                return Status::fault("frame batch lost exact authority");
            }
            if (auto status = visit(descriptors_[frame.index]); !status)
            {
                return status;
            }
        }
        return {};
    }

    [[nodiscard]] bool live(const PhysicalFrame& frame) const
    {
        return descriptor(frame) != nullptr;
    }

    // The current handle of an allocated frame.
    [[nodiscard]] Result<PhysicalFrame> handle_at(usize index) const;
    [[nodiscard]] Result<usize> index_of(uptr address) const;

    [[nodiscard]] bool initialized() const
    {
        return frame_count_ != 0;
    }

    [[nodiscard]] usize page_size() const
    {
        return page_size_;
    }

    [[nodiscard]] usize total_frames() const
    {
        return frame_count_;
    }

    [[nodiscard]] usize free_frames() const
    {
        return frame_count_ - used_count_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] usize used_frames() const
    {
        return used_count_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::span<const FrameRange> ranges() const
    {
        return ranges_;
    }

private:
    friend class user::native::NativePagePool;
    using CreditLock = smp::RankedSpinLock<smp::LockRank::promise>;

    struct alignas(64) Credit
    {
        CreditLock lock{};
        std::atomic<bool> populated{};
        const user::native::NativePagePool* owner{};
        usize active{}, spare{}, recalled{};
    };

    static constexpr usize credit_limit = 8;
    std::array<Credit, smp::shared_smp_state ? smp::max_cpus : 0> credits_{};
    bool exchange_credit(const user::native::NativePagePool* owner, usize count, bool reserve);
    bool cache_cancelled(const user::native::NativePagePool* owner, usize count);
    usize collect_credits(const user::native::NativePagePool* owner);
    bool admits_locked(usize count, usize reserve = 0);
    Status promise(usize count);
    Status cancel(usize count);
    Result<PhysicalFrame> commit_locked();
    Status release_contiguous_locked(PhysicalFrame first, usize count, ChargeAccount& account);
    Status restore(PhysicalFrame frame);

    using Lock = smp::FineLock<smp::LockRank::frame>;
    using Guard = Lock::Guard;
    using ReclaimLock = smp::FineLock<smp::LockRank::reclaim>;

    bool reclaim_clean(usize goal = 1);
    void finish_request(Cache& cache);

    template <typename Operation>
    Result<PhysicalFrame> with_reclaim(usize count, ChargeAccount* account, Operation operation, usize reserve = 0)
    {
        usize goal = count;
        for (bool retry = false;; retry = true)
        {
            {
                const Guard guard(lock_);
                auto result = operation();
                if (result || retry || result.status().code() != StatusCode::no_memory
                    || (account && account->limit() && count > account->limit() - account->used()))
                {
                    return result;
                }
                const auto free = free_frames() - promised_;
                if (reserve > free && reserve - free <= ~usize{0} - count)
                {
                    goal += reserve - free;
                }
            }
            // A cache returns frames under its own lock, outside lock_.
            if (!reclaim_clean(goal))
            {
                return Status::no_memory("no reclaimable physical frames");
            }
        }
    }

    [[nodiscard]] bool used(usize index) const;
    void mark(usize index, bool value);

    [[nodiscard]] bool current_generation(const PhysicalFrame& frame) const
    {
        return frame.owner == this && frame.index < frame_count_ && frame.generation != 0
               && descriptors_[frame.index].generation == frame.generation;
    }

    [[nodiscard]] const FrameRange* range_for(usize index) const
    {
        usize low = 0;
        usize high = ranges_.size();
        while (low < high)
        {
            const usize middle = low + (high - low) / 2;
            const auto& range = ranges_[middle];
            if (index < range.first_index)
            {
                high = middle;
            }
            else if (index - range.first_index >= range.count)
            {
                low = middle + 1;
            }
            else
            {
                return &range;
            }
        }
        return nullptr;
    }

    [[nodiscard]] uptr address_for(usize index) const;
    [[nodiscard]] bool exact(const PhysicalFrame& frame) const;
    PhysicalFrame take(usize index);
    // The caller holds lock_.
    Result<PhysicalFrame> allocate_locked(usize reserve = 0);
    Result<PhysicalFrame> contiguous_locked(
        usize count,
        ChargeAccount& account,
        usize alignment,
        usize reserve,
        uptr maximum_start
    );
    Status release_locked(PhysicalFrame frame);
    [[nodiscard]] Result<PhysicalFrame> handle_at_locked(usize index) const;
    void add_used(usize count, bool take);

    mutable Lock lock_{};
    ReclaimLock reclaim_lock_{};
    Cache* caches_{};
    std::atomic<usize> deferred_{};
    std::atomic<u32> pressure_{};
    usize promised_{};
    usize page_size_{4096};
    usize frame_count_{0};
    std::atomic<usize> used_count_{0};

    // Weak free-frame cache. Another CPU or a contiguous run can take
    // any entry via the bitmap, even after this CPU goes offline.
    struct LocalFrames
    {
        std::array<u32, 8> indices{};
        u32 count{};
    };

    std::array<LocalFrames, smp::shared_smp_state ? smp::max_cpus : 0> local_{};
    usize next_free_hint_{0}, next_run_{};
    u64 next_generation_{1};
    std::span<u64> bitmap_{};
    std::span<PageDescriptor> descriptors_{};
    std::span<FrameRange> ranges_{};
};

// Caller-owned metadata storage for a region set with a known bound.
template <usize Frames, usize Ranges = 1>
struct FrameMetadataStorage
{
    alignas(
        FrameAllocator::metadata_alignment
    ) std::array<std::byte, FrameAllocator::metadata_bytes_for(Frames, Ranges)> bytes{};
};

} // namespace ok::memory

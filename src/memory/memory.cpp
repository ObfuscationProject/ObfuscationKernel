#include "ok/memory/memory.hpp"

#include "ok/memory/physical_map.hpp"

namespace ok::memory
{
namespace
{

// Sweep byte boundaries before page alignment: reservations always win and
// adjacent usable fragments may together cover a complete physical page.
// `emit(base, count)` receives each eligible page run in ascending order.
template <typename Emit>
Status sweep_usable(std::span<const MemoryRegion> regions, usize page_size, Emit&& emit)
{
    if (page_size == 0 || (page_size & (page_size - 1)) != 0)
    {
        return Status::invalid_argument("page size must be a power of two");
    }
    constexpr uptr address_limit = ~uptr{0};
    uptr cursor = address_limit;
    for (const auto& region : regions)
    {
        if (region.size > address_limit - region.base)
        {
            return Status::overflow("physical memory region wraps the address space");
        }
        if (region.size != 0 && region.base < cursor)
        {
            cursor = region.base;
        }
    }
    auto append = [&](uptr start, uptr end) -> Status
    {
        const usize adjustment = (page_size - (start % page_size)) % page_size;
        if (adjustment >= end - start)
        {
            return Status::success();
        }
        start += adjustment;
        end -= end % page_size;
        if (end <= start)
        {
            return Status::success();
        }
        return emit(start, (end - start) / page_size);
    };
    bool in_usable_run = false;
    uptr run_start = 0;
    while (true)
    {
        bool usable = false;
        bool reserved = false;
        bool next_found = false;
        uptr next = address_limit;
        for (const auto& region : regions)
        {
            if (region.size == 0)
            {
                continue;
            }
            const uptr end = region.base + region.size;
            if (region.base <= cursor && cursor < end)
            {
                usable |= region.type == RegionType::usable;
                reserved |= region.type != RegionType::usable;
            }
            for (const uptr boundary : {region.base, end})
            {
                if (boundary > cursor && (!next_found || boundary < next))
                {
                    next = boundary;
                    next_found = true;
                }
            }
        }
        if (!next_found)
        {
            break;
        }
        if (usable && !reserved)
        {
            if (!in_usable_run)
            {
                run_start = cursor;
                in_usable_run = true;
            }
        }
        else if (in_usable_run)
        {
            if (auto status = append(run_start, cursor); !status.ok())
            {
                return status;
            }
            in_usable_run = false;
        }
        cursor = next;
    }
    if (in_usable_run)
    {
        return append(run_start, cursor);
    }
    return Status::success();
}

// Branch-based search: several profiles have no count-trailing-zeros
// instruction and the libgcc fallback does not link into every kernel model.
[[nodiscard]] usize lowest_clear_bit(u64 bits)
{
    u64 clear = ~bits;
    usize index = 0;
    for (usize width = 32; width != 0; width /= 2)
    {
        const u64 mask = (u64{1} << width) - 1;
        if ((clear & mask) == 0)
        {
            clear >>= width;
            index += width;
        }
    }
    return index;
}

struct SweepTotals
{
    usize frames{0};
    usize ranges{0};
};

Result<SweepTotals> count_usable(std::span<const MemoryRegion> regions, usize page_size)
{
    SweepTotals totals;
    auto status = sweep_usable(
        regions,
        page_size,
        [&](uptr, usize count) -> Status
        {
            if (count > ~usize{0} - totals.frames)
            {
                return Status::overflow("physical frame count overflows");
            }
            totals.frames += count;
            ++totals.ranges;
            return Status::success();
        }
    );
    if (!status.ok())
    {
        return status;
    }
    if (totals.frames == 0)
    {
        return Status::no_memory("no complete usable physical frames");
    }
    // The descriptor array must itself be addressable.
    if (totals.frames > (~usize{0} - FrameAllocator::metadata_alignment) / (sizeof(PageDescriptor) + 1)
        || totals.ranges > ~usize{0} / sizeof(FrameAllocator::FrameRange) / 2)
    {
        return Status::overflow("frame metadata size overflows");
    }
    return totals;
}

} // namespace

Result<usize> FrameAllocator::metadata_bytes(std::span<const MemoryRegion> regions, usize page_size)
{
    auto totals = count_usable(regions, page_size);
    if (!totals)
    {
        return totals.status();
    }
    return metadata_bytes_for(totals.value().frames, totals.value().ranges);
}

Status FrameAllocator::initialize(std::span<const MemoryRegion> regions, usize page_size, std::span<std::byte> metadata)
{
    const Guard guard(lock_);
    if (promised_)
    {
        admits_locked(free_frames());
    }
    if (used_count_.load(std::memory_order_relaxed) != 0 || promised_)
    {
        return Status::busy("physical frames are still owned");
    }
    auto totals = count_usable(regions, page_size);
    if (!totals)
    {
        return totals.status();
    }
    const auto [frames, range_count] = totals.value();
    if (metadata.data() == nullptr || metadata.size() < metadata_bytes_for(frames, range_count))
    {
        return Status::no_memory("frame allocator metadata storage is too small");
    }

    const uptr start = reinterpret_cast<uptr>(metadata.data());
    const uptr aligned = (start + metadata_alignment - 1) & ~uptr{metadata_alignment - 1};
    std::byte* cursor = metadata.data() + (aligned - start);
    const usize words = (frames + 63) / 64;
    bitmap_ = {reinterpret_cast<u64*>(cursor), words};
    cursor += words * sizeof(u64);
    descriptors_ = {reinterpret_cast<PageDescriptor*>(cursor), frames};
    cursor += frames * sizeof(PageDescriptor);
    ranges_ = {reinterpret_cast<FrameRange*>(cursor), range_count};
    for (auto& word : bitmap_)
    {
        word = 0;
    }
    // Bits past the last frame stay set so the word scan never yields them.
    if (frames % 64 != 0)
    {
        bitmap_[words - 1] = ~u64{0} << (frames % 64);
    }
    for (auto& descriptor : descriptors_)
    {
        descriptor = {};
    }
    usize index = 0;
    usize range = 0;
    static_cast<void>(sweep_usable(
        regions,
        page_size,
        [&](uptr base, usize count) -> Status
        {
            ranges_[range++] = FrameRange{.base = base, .first_index = index, .count = count};
            index += count;
            return Status::success();
        }
    ));
    page_size_ = page_size;
    frame_count_ = frames;
    next_free_hint_ = next_run_ = 0;
    for (auto& cache : local_)
    {
        cache.count = 0;
    }
    // Preserve the generation sequence across reinitialization so old handles stay stale.
    return Status::success();
}

bool FrameAllocator::used(usize index) const
{
    return ((bitmap_[index / 64] >> (index % 64)) & 1u) != 0;
}

void FrameAllocator::mark(usize index, bool value)
{
    const u64 mask = u64{1} << (index % 64);
    if (value)
    {
        bitmap_[index / 64] |= mask;
    }
    else
    {
        bitmap_[index / 64] &= ~mask;
    }
}

uptr FrameAllocator::address_for(usize index) const
{
    const auto* range = range_for(index);
    return range ? range->base + (index - range->first_index) * page_size_ : 0;
}

Result<usize> FrameAllocator::index_of(uptr address) const
{
    if (frame_count_ == 0)
    {
        return Status::not_initialized("physical frame allocator is not initialized");
    }
    usize low = 0;
    usize high = ranges_.size();
    while (low < high)
    {
        const usize middle = low + (high - low) / 2;
        const auto& range = ranges_[middle];
        if (address < range.base)
        {
            high = middle;
        }
        else if ((address - range.base) / page_size_ >= range.count)
        {
            low = middle + 1;
        }
        else if ((address - range.base) % page_size_ != 0)
        {
            return Status::invalid_argument("frame address is not page aligned");
        }
        else
        {
            return range.first_index + (address - range.base) / page_size_;
        }
    }
    return Status::not_found("address is not a managed physical frame");
}

bool FrameAllocator::exact(const PhysicalFrame& frame) const
{
    return current_generation(frame) && address_for(frame.index) == frame.address;
}

PageDescriptor* FrameAllocator::descriptor(const PhysicalFrame& frame)
{
    const Guard guard(lock_);
    return exact(frame) ? &descriptors_[frame.index] : nullptr;
}

const PageDescriptor* FrameAllocator::descriptor(const PhysicalFrame& frame) const
{
    const Guard guard(lock_);
    return exact(frame) ? &descriptors_[frame.index] : nullptr;
}

Result<PhysicalFrame> FrameAllocator::handle_at(usize index) const
{
    const Guard guard(lock_);
    return handle_at_locked(index);
}

Result<PhysicalFrame> FrameAllocator::handle_at_locked(usize index) const
{
    if (index >= frame_count_ || descriptors_[index].generation == 0)
    {
        return Status::not_found("physical frame is not allocated");
    }
    return PhysicalFrame{
        .address = address_for(index),
        .index = index,
        .owner = this,
        .generation = descriptors_[index].generation
    };
}

void FrameAllocator::add_used(usize count, bool take)
{
    const auto used = used_count_.load(std::memory_order_relaxed);
    used_count_.store(take ? used + count : used - count, std::memory_order_relaxed);
}

PhysicalFrame FrameAllocator::take(usize index)
{
    mark(index, true);
    add_used(1, true);
    descriptors_[index] = PageDescriptor{.generation = next_generation_++};
    return PhysicalFrame{
        .address = address_for(index),
        .index = index,
        .owner = this,
        .generation = descriptors_[index].generation
    };
}

void FrameAllocator::register_cache(Cache& cache)
{
    const ReclaimLock::Guard guard(reclaim_lock_);
    cache.next = caches_;
    cache.previous = &caches_;
    if (caches_)
    {
        caches_->previous = &cache.next;
    }
    caches_ = &cache;
}

void FrameAllocator::unregister_cache(Cache& cache)
{
    const ReclaimLock::Guard guard(reclaim_lock_);
    if (cache.previous)
    {
        finish_request(cache);
        *cache.previous = cache.next;
        if (cache.next)
        {
            cache.next->previous = cache.previous;
        }
        cache.previous = nullptr;
    }
}

void FrameAllocator::finish_request(Cache& cache)
{
    if (cache.requested)
    {
        cache.requested = false;
        deferred_.store(deferred_.load(std::memory_order_relaxed) - 1, std::memory_order_release);
    }
}

void FrameAllocator::set_cache_busy(bool& busy, bool value)
{
    const ReclaimLock::Guard guard(reclaim_lock_);
    busy = value;
    if (value || !deferred_.load(std::memory_order_relaxed))
    {
        return;
    }
    for (auto* cache = caches_; cache; cache = cache->next)
    {
        if (cache->busy == &busy && cache->requested)
        {
            auto freed = cache->evict(*cache);
            if (pressure_enabled && freed < cache->goal)
            {
                cache->second_chance = false;
                cache->goal -= freed;
                freed += cache->evict(*cache);
            }
            counters.stolen.fetch_add(static_cast<u32>(freed), std::memory_order_relaxed);
            finish_request(*cache);
        }
    }
}

bool FrameAllocator::reclaim_clean(usize goal)
{
    const ReclaimLock::Guard guard(reclaim_lock_);
    usize released = 0;
    usize deferred = 0;
    for (auto* cache = caches_; cache; cache = cache->next)
    {
        cache->goal = pressure_enabled ? goal : ~usize{0};
        cache->second_chance = pressure_enabled;
        if (!cache->busy || !*cache->busy)
        {
            if (!pressure_enabled || released < goal)
            {
                cache->goal -= released;
                released += cache->evict(*cache);
            }
            cache->requested = false;
        }
        else
        {
            cache->requested = true;
            ++deferred;
        }
    }
    if (pressure_enabled && released < goal)
    {
        for (auto* cache = caches_; cache && released < goal; cache = cache->next)
        {
            if (cache->requested)
            {
                continue;
            }
            cache->second_chance = false;
            cache->goal = goal - released;
            released += cache->evict(*cache);
        }
    }
    counters.stolen.fetch_add(static_cast<u32>(released), std::memory_order_relaxed);
    deferred_.store(deferred, std::memory_order_release);
    if (deferred)
    {
        pressure_.store(pressure_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    return released != 0;
}

// A local exchange changes neither the physical charge nor the quota.
bool FrameAllocator::exchange_credit(const user::native::NativePagePool* owner, usize count, bool reserve)
{
    const auto cpu = smp::current_cpu();
    if (!count || count > credit_limit || cpu >= credits_.size())
    {
        return false;
    }
    auto& slot = credits_[cpu];
    if (!slot.populated.load(std::memory_order_relaxed))
    {
        return false;
    }
    const CreditLock::Guard guard(slot.lock);
    auto& from = reserve ? slot.spare : slot.active;
    auto& to = reserve ? slot.active : slot.spare;
    if (slot.owner != owner || from < count)
    {
        return false;
    }
    from -= count;
    to += count;
    return true;
}

bool FrameAllocator::cache_cancelled(const user::native::NativePagePool* owner, usize count)
{
    const auto cpu = smp::current_cpu();
    if (cpu >= credits_.size() || !count || count > credit_limit)
    {
        return false;
    }
    // Serialize new deposits with a pressure sweep.
    const Guard guard(lock_);
    auto& slot = credits_[cpu];
    const CreditLock::Guard held(slot.lock);
    if ((slot.owner && slot.owner != owner) || slot.spare + slot.active + slot.recalled + count > credit_limit)
    {
        return false;
    }
    slot.owner = owner;
    slot.spare += count;
    slot.populated.store(true, std::memory_order_relaxed);
    return true;
}

// Under the owning pool lock, consolidate before migration or a quota decision.
usize FrameAllocator::collect_credits(const user::native::NativePagePool* owner)
{
    const Guard guard(lock_);
    usize active = 0;
    for (auto& slot : credits_)
    {
        const CreditLock::Guard held(slot.lock);
        if (slot.owner == owner)
        {
            active += slot.active + slot.recalled;
            promised_ -= slot.spare;
            slot.active = slot.recalled = slot.spare = 0;
            slot.owner = nullptr;
            slot.populated.store(false, std::memory_order_relaxed);
        }
    }
    return active;
}

bool FrameAllocator::admits_locked(usize count, usize reserve)
{
    const auto fits = [&]
    {
        const auto free = free_frames() - promised_;
        return count <= free && reserve <= free - count;
    };
    if (const bool enough = fits(); enough || !promised_)
    {
        return enough;
    }
    // Close each window before moving on. A concurrent local cancel
    // cannot strand new slack behind the sweep, even on a parked CPU.
    for (auto& slot : credits_)
    {
        const CreditLock::Guard held(slot.lock);
        promised_ -= slot.spare;
        slot.recalled += slot.active;
        slot.spare = slot.active = 0;
        if (!slot.recalled)
        {
            slot.owner = nullptr;
            slot.populated.store(false, std::memory_order_relaxed);
        }
    }
    return fits();
}

Status FrameAllocator::promise(usize count)
{
    usize deficit{};
    const auto attempt = [&]
    {
        const Guard guard(lock_);
        if (!admits_locked(count))
        {
            deficit = count - (free_frames() - promised_);
            return false;
        }
        promised_ += count;
        return true;
    };
    return attempt() || (reclaim_clean(deficit) && attempt()) ? Status{}
                                                              : Status::no_memory("no backing for user pages");
}

Status FrameAllocator::cancel(usize count)
{
    const Guard guard(lock_);
    if (count > promised_)
    {
        return Status::fault("physical frame promise underflow");
    }
    promised_ -= count;
    return {};
}

Result<PhysicalFrame> FrameAllocator::commit_locked()
{
    smp::check_held(lock_, "FrameAllocator::commit_locked");
    if (!promised_)
    {
        return Status::fault("missing physical frame promise");
    }
    --promised_;
    auto frame = allocate_locked();
    if (!frame)
    {
        ++promised_;
    }
    return frame;
}

Status FrameAllocator::restore(PhysicalFrame frame)
{
    const Guard guard(lock_);
    if (auto status = release_locked(frame); !status)
    {
        return status;
    }
    ++promised_;
    return {};
}

Result<PhysicalFrame> FrameAllocator::allocate()
{
    return with_reclaim(1, nullptr, [&] { return allocate_locked(); });
}

Result<PhysicalFrame> FrameAllocator::allocate_locked(usize reserve)
{
    if (frame_count_ == 0)
    {
        return Status::not_initialized("physical frame allocator is not initialized");
    }
    if (!admits_locked(1, reserve))
    {
        return Status::no_memory("physical frame allocator exhausted");
    }
    if (next_generation_ == 0)
    {
        return Status::overflow("physical frame ownership sequence exhausted");
    }
    if (const auto cpu = smp::current_cpu(); cpu < local_.size())
    {
        auto& cache = local_[cpu];
        while (cache.count)
        {
            const auto index = cache.indices[--cache.count];
            if (!used(index))
            {
                return take(index);
            }
        }
    }
    const usize words = bitmap_.size();
    for (usize scanned = 0; scanned <= words; ++scanned)
    {
        const usize word = (next_free_hint_ / 64 + scanned) % words;
        const u64 bits = bitmap_[word];
        if (bits == ~u64{0})
        {
            continue;
        }
        const usize index = word * 64 + lowest_clear_bit(bits);
        auto frame = take(index);
        next_free_hint_ = index + 1 < frame_count_ ? index + 1 : 0;
        return frame;
    }
    return Status::no_memory("physical frame allocator exhausted");
}

Result<PhysicalFrame> FrameAllocator::allocate(ChargeAccount& account, usize reserve)
{
    return with_reclaim(
        1,
        &account,
        [&]() -> Result<PhysicalFrame>
        {
            if (auto status = account.charge(1); !status)
            {
                return status;
            }
            auto frame = allocate_locked(reserve);
            if (!frame)
            {
                static_cast<void>(account.uncharge(1));
            }
            return frame;
        },
        reserve
    );
}

Result<PhysicalFrame> FrameAllocator::allocate_contiguous(
    usize count,
    ChargeAccount& account,
    usize alignment,
    usize reserve,
    uptr maximum_start
)
{
    return with_reclaim(
        count,
        &account,
        [&] { return contiguous_locked(count, account, alignment, reserve, maximum_start); },
        reserve
    );
}

Result<PhysicalFrame> FrameAllocator::contiguous_locked(
    usize count,
    ChargeAccount& account,
    usize alignment,
    usize reserve,
    uptr maximum_start
)
{
    if (frame_count_ == 0)
    {
        return Status::not_initialized("physical frame allocator is not initialized");
    }
    if (count == 0)
    {
        return Status::invalid_argument("contiguous frame request is empty");
    }
    if (alignment & (alignment - 1))
    {
        return Status::invalid_argument("contiguous frame alignment is not a power of two");
    }
    if (!admits_locked(count, reserve))
    {
        return Status::no_memory("physical frame allocator exhausted");
    }
    if (!next_generation_ || count > ~u64{0} - next_generation_)
    {
        return Status::overflow("physical frame ownership sequence exhausted");
    }
    // Wrap candidate starts, not runs: a free run may straddle the hint.
    for (usize pass = 0; pass < (next_run_ ? 2u : 1u); ++pass)
    {
        for (const auto& range : ranges_)
        {
            const auto end = range.first_index + range.count;
            if (range.count < count || (pass && range.first_index >= next_run_))
            {
                continue;
            }
            auto first = !pass && next_run_ > range.first_index ? next_run_ : range.first_index;
            while (first <= end - count && (!pass || first < next_run_))
            {
                const auto address = range.base + (first - range.first_index) * page_size_;
                if (address > maximum_start)
                {
                    break;
                }
                if (alignment && address % alignment)
                {
                    first += (alignment - address % alignment) / page_size_;
                    continue;
                }
                usize length = 0;
                while (length < count && !used(first + length))
                {
                    ++length;
                }
                if (length != count)
                {
                    first += length + 1;
                    continue;
                }
                if (auto status = account.charge(count); !status.ok())
                {
                    return status;
                }
                // The whole run is free in this range. Issue distinct
                // generations but publish the usage count only once.
                const PhysicalFrame head{address, first, this, next_generation_};
                for (usize i = 0; i < count; ++i)
                {
                    mark(first + i, true);
                    descriptors_[first + i] = PageDescriptor{.generation = next_generation_++};
                }
                add_used(count, true);
#ifdef OK_HOSTED_LOCK_MODEL
                ++run_charges;
#endif
                next_run_ = first + count == frame_count_ ? 0 : first + count;
                return head;
            }
        }
    }
    return Status::no_memory("no physically contiguous frame run");
}

Status FrameAllocator::release_contiguous(PhysicalFrame first, usize count, ChargeAccount& account)
{
    const Guard guard(lock_);
    return release_contiguous_locked(first, count, account);
}

Status FrameAllocator::release_contiguous_locked(PhysicalFrame first, usize count, ChargeAccount& account)
{
    if (count == 0 || !current_generation(first) || count > frame_count_ - first.index)
    {
        return Status::invalid_argument("contiguous frame run handle is invalid or stale");
    }
    // A run never crosses a physical gap. Check each used bit and each
    // range boundary without searching the range table for every page.
    const FrameRange* range = nullptr;
    for (usize i = 0; i < count; ++i)
    {
        const auto index = first.index + i;
        if (!range || index - range->first_index >= range->count)
        {
#ifdef OK_HOSTED_LOCK_MODEL
            ++run_ranges;
#endif
            range = range_for(index);
            if (!range || range->base + (index - range->first_index) * page_size_ != first.address + i * page_size_)
            {
                return Status::invalid_argument("contiguous frame run crosses a physical gap");
            }
        }
        if (!used(index))
        {
            return Status::invalid_argument("contiguous frame run is not wholly owned");
        }
    }
    if (account.used() < count)
    {
        return Status::invalid_argument("contiguous frame release has no matching charge");
    }
    for (usize i = 0; i < count; ++i)
    {
        mark(first.index + i, false);
        descriptors_[first.index + i] = {};
    }
    add_used(count, false);
    if (first.index < next_free_hint_)
    {
        next_free_hint_ = first.index;
    }
    static_cast<void>(account.uncharge(count));
    return Status::success();
}

Status FrameAllocator::release(PhysicalFrame frame)
{
    const Guard guard(lock_);
    return release_locked(frame);
}

Status FrameAllocator::release_locked(PhysicalFrame frame)
{
    if (!exact(frame) || !used(frame.index))
    {
        return Status::invalid_argument("physical frame ownership handle is invalid or stale");
    }
    if (const auto cpu = smp::current_cpu(); cpu < local_.size() && frame_count_ >= 128 && frame.index <= ~u32{0})
    {
        auto& cache = local_[cpu];
        if (cache.count < cache.indices.size())
        {
            cache.indices[cache.count++] = static_cast<u32>(frame.index);
        }
    }
    mark(frame.index, false);
    descriptors_[frame.index] = {};
    add_used(1, false);
    if (frame.index < next_free_hint_)
    {
        next_free_hint_ = frame.index;
    }
    return Status::success();
}

Status FrameAllocator::release(PhysicalFrame frame, ChargeAccount& account)
{
    const Guard guard(lock_);
    if (!exact(frame) || !used(frame.index))
    {
        return Status::invalid_argument("physical frame ownership handle is invalid or stale");
    }
    if (account.used() == 0)
    {
        return Status::invalid_argument("physical frame release has no matching charge");
    }
    if (auto status = release_locked(frame); !status.ok())
    {
        return status;
    }
    static_cast<void>(account.uncharge(1));
    return Status::success();
}

Status MemoryManager::initialize(std::span<const MemoryRegion> regions, usize page_size, std::span<std::byte> metadata)
{
    if (auto status = frames_.initialize(regions, page_size, metadata); !status.ok())
    {
        return status;
    }
    metadata_region_ = {};
    return Status::success();
}

Status MemoryManager::initialize(const PhysicalMemoryMap& map, usize page_size, uptr direct_offset)
{
    if (!map.normalized())
    {
        return Status::not_initialized("physical memory map is not normalized");
    }
    if (page_size == 0 || (page_size & (page_size - 1)) != 0)
    {
        return Status::invalid_argument("page size must be a power of two");
    }
    // One extra slot holds the carved metadata reservation.
    std::array<MemoryRegion, max_discovered_regions + 1> regions{};
    const auto usable = map.usable();
    for (usize i = 0; i < usable.size(); ++i)
    {
        if (usable[i].base > ~uptr{0} - direct_offset || usable[i].size > ~uptr{0} - (usable[i].base + direct_offset))
        {
            return Status::overflow("direct-map address of usable RAM wraps");
        }
        regions[i] = {.base = usable[i].base + direct_offset, .size = usable[i].size, .type = RegionType::usable};
    }
    auto required = FrameAllocator::metadata_bytes({regions.data(), usable.size()}, page_size);
    if (!required)
    {
        return required.status();
    }
    const usize carve = (required.value() + page_size - 1) & ~(page_size - 1);
    // Top-down keeps low RAM for consumers with address limits. The carve must
    // leave at least one managed page behind.
    for (usize i = usable.size(); i-- != 0;)
    {
        if (regions[i].size <= carve)
        {
            continue;
        }
        const MemoryRegion metadata{
            .base = regions[i].base + regions[i].size - carve,
            .size = carve,
            .type = RegionType::reserved
        };
        regions[usable.size()] = metadata;
        if (auto status = frames_.initialize(
                {regions.data(), usable.size() + 1},
                page_size,
                {reinterpret_cast<std::byte*>(metadata.base), metadata.size}
            );
            !status.ok())
        {
            return status;
        }
        metadata_region_ = metadata;
        return Status::success();
    }
    return Status::no_memory("no usable range can hold the frame allocator metadata");
}

} // namespace ok::memory

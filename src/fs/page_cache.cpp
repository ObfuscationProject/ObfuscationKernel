#include "ok/fs/page_cache.hpp"

#include "../core/storage_accounting.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/clock.hpp"
#include "ok/smp/lock.hpp"
#include "path_metrics.hpp"
#include "split_sync.hpp"
#include "storage_work.hpp"

namespace ok::fs
{

namespace
{
memory::MemoryManager* storage_memory{};

void account_pages(memory::FrameAllocator& frames, uptr delta)
{
    if constexpr (memory::pressure_enabled)
    {
        frames.counters.cached.fetch_add(static_cast<u32>(delta), std::memory_order_relaxed);
    }
    smp::detail::owner_add(cache_delta[smp::current_cpu()].pages, delta);
}

void account_dirty(memory::FrameAllocator& frames, uptr delta)
{
    if constexpr (memory::pressure_enabled)
    {
        frames.counters.dirty.fetch_add(static_cast<u32>(delta), std::memory_order_relaxed);
    }
    smp::detail::owner_add(cache_delta[smp::current_cpu()].dirty, delta);
}
} // namespace

void set_storage_page_memory(memory::MemoryManager* memory)
{
    storage_memory = memory;
}

memory::MemoryManager* storage_page_memory()
{
    return storage_memory;
}

namespace
{
struct StorageWork
{
    StorageHousekeeping hook{};
    void* context{};
    u64 last{};
    bool ran{};
    SyncTicket ticket{};
};

std::array<StorageWork, 8> volumes{};

Status advance_storage(StorageWork& work, u64 now_ns)
{
    auto& [housekeeping_hook, housekeeping_context, housekeeping_last, housekeeping_ran, periodic] = work;
    if (!housekeeping_hook)
    {
        return Status::success();
    }
#if defined(OK_KERNEL_FREESTANDING)
    periodic.started = now_ns;
    periodic.yield = [](u64 start)
    {
        const auto now = arch::monotonic_nanoseconds();
        return now && now.value() - start >= 2'000'000;
    };
#endif
    if (periodic.mount)
    {
        const auto status = periodic.poll();
        if (periodic.mount)
        {
            return {};
        }
        if (!status)
        {
            housekeeping_hook = nullptr;
            return status;
        }
        if (!std::exchange(periodic.retry, false))
        {
            return status;
        }
        // Helping a different checkpoint did not run the age check.
        ++periodic.joins;
        housekeeping_ran = false;
    }
    if (housekeeping_ran && now_ns >= housekeeping_last
        && now_ns - housekeeping_last < storage_housekeeping_interval_ns)
    {
        return Status::success();
    }
    housekeeping_ran = true;
    housekeeping_last = now_ns;
    const SyncScope scope(nullptr, periodic);
    const auto status = housekeeping_hook(housekeeping_context, now_ns);
    if (!periodic.mount || !periodic.retry)
    {
        periodic.joins = 0;
    }
    if (periodic.mount)
    {
        return {};
    }
    if (!status)
    {
        housekeeping_hook = nullptr;
    }
    return status;
}

} // namespace

Status add_storage_housekeeping(StorageHousekeeping hook, void* context)
{
    if (!hook)
    {
        return Status::invalid_argument();
    }
    StorageWork* available{};
    for (auto& work : volumes)
    {
        if (work.hook && work.context == context)
        {
            return Status::already_exists();
        }
        if (!available && !work.hook)
        {
            available = &work;
        }
    }
    if (!available)
    {
        return Status::no_memory("storage housekeeping slots exhausted");
    }
    *available = {hook, context};
    storage_deadline = 0;
    return {};
}

Status stop_storage_housekeeping()
{
    storage_deadline = ~u64{0};
    Status status{};
    const smp::SpinningScope spinning;
    for (auto& work : volumes)
    {
        if (work.ticket.mount)
        {
            if (auto drained = work.ticket.poll(true); !drained && status)
            {
                status = drained;
            }
        }
        work = {};
    }
    return status;
}

void set_storage_housekeeping(StorageHousekeeping hook, void* context)
{
    static_cast<void>(stop_storage_housekeeping());
    if (hook)
    {
        static_cast<void>(add_storage_housekeeping(hook, context));
    }
}

Status run_storage_housekeeping(u64 now_ns)
{
    auto* pressure = memory::pressure_enabled && storage_memory ? &storage_memory->frames().counters : nullptr;
    const bool flush = pressure && pressure->writeback.load(std::memory_order_acquire);
    bool pending = false;
    Status result{};
    storage_deadline = ~u64{0};
    // A pending tag on one device must not consume another device's turn.
    for (auto& work : volumes)
    {
        if (!work.hook)
        {
            continue;
        }
        if (flush)
        {
            work.ran = false;
        }
        if (auto status = advance_storage(work, now_ns); !status && result)
        {
            result = status;
        }
        if (!work.hook)
        {
            continue;
        }
        const auto& ticket = work.ticket;
        pending |= ticket.mount || !work.ran;
        const auto start = ticket.mount ? now_ns : work.last;
        const u64 delay = ticket.mount ? 1'000'000 : storage_housekeeping_interval_ns;
        const auto next = ticket.mount && !ticket.waiting ? 0 : (start > ~u64{0} - delay ? ~u64{0} : start + delay);
        if (next < storage_deadline)
        {
            storage_deadline = next;
        }
    }
    if (flush && !pending)
    {
        pressure->writeback.store(false, std::memory_order_release);
    }
    return result;
}

FilePageCache::~FilePageCache()
{
    if (entries_)
    {
        memory_->frames().unregister_cache(*this);
    }
    // Best effort: pinned or dirty pages stay owned rather than freed under a user.
    static_cast<void>(clear());
}

Status FilePageCache::bind(memory::MemoryManager& memory, memory::ChargeAccount& pages, const bool* provider_busy)
{
    if (memory_ != nullptr)
    {
        return Status::already_exists("page cache is already bound");
    }
    if (!memory.objects().initialized() || memory.frames().page_size() != 4096)
    {
        return Status::not_initialized("page cache requires boot-discovered frames and kernel objects");
    }
    memory_ = &memory;
    pages_ = &pages;
    busy = provider_busy;
    evict = [](Cache& cache) -> usize
    {
        auto result = static_cast<FilePageCache&>(cache).evict_batch(cache.goal, cache.second_chance);
        return result ? result.value() : 0;
    };
    return Status::success();
}

usize FilePageCache::position(u64 index) const
{
    // Dense files and sequential appends need no binary search.
    if (count_ && index > entries_[count_ - 1].index)
    {
        return count_;
    }
    if (index < count_ && entries_[static_cast<usize>(index)].index == index)
    {
        return static_cast<usize>(index);
    }
    usize low = 0;
    usize high = count_;
    while (low < high)
    {
        OK_PATH_COUNT(page_probes);
        const usize middle = low + (high - low) / 2;
        if (entries_[middle].index < index)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    return low;
}

memory::PageDescriptor* FilePageCache::state(u64 index) const
{
    const usize at = position(index);
    if (at == count_ || entries_[at].index != index)
    {
        return nullptr;
    }
    auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
    return descriptor && descriptor->kind == static_cast<u8>(memory::PageKind::page_cache) ? descriptor : nullptr;
}

Result<memory::PhysicalFrame> FilePageCache::lookup(u64 index) const
{
    OK_PATH_COUNT(page_lookups);
    if (memory_ == nullptr)
    {
        return Status::not_initialized("page cache is not bound");
    }
    const usize at = position(index);
    if (at == count_ || entries_[at].index != index)
    {
        return Status::not_found("file page is not cached");
    }
    if constexpr (memory::pressure_enabled)
    {
        if (auto* descriptor = memory_->frames().descriptor(entries_[at].frame))
        {
            descriptor->flags |= recent_flag;
        }
    }
    return entries_[at].frame;
}

Status FilePageCache::grow(memory::AllocationContext context)
{
    const usize capacity = capacity_ ? capacity_ * 2 : 8;
    if (capacity > ~usize{0} / sizeof(Entry))
    {
        return Status::overflow("page cache index overflows");
    }
    auto storage = memory_->objects().allocate(capacity * sizeof(Entry), objects_, context);
    if (!storage)
    {
        return storage.status();
    }
    auto* entries = static_cast<Entry*>(storage.value());
    for (usize i = 0; i < count_; ++i)
    {
        entries[i] = entries_[i];
    }
    if (entries_ != nullptr)
    {
        if (auto status = memory_->objects().release(entries_, capacity_ * sizeof(Entry), objects_); !status.ok())
        {
            static_cast<void>(memory_->objects().release(entries, capacity * sizeof(Entry), objects_));
            return status;
        }
    }
    if (!entries_)
    {
        memory_->frames().register_cache(*this);
    }
    entries_ = entries;
    capacity_ = capacity;
    return Status::success();
}

Result<memory::PhysicalFrame> FilePageCache::obtain(u64 index, memory::AllocationContext context)
{
    if (auto found = lookup(index); found || found.status().code() != StatusCode::not_found)
    {
        return found;
    }
    if (count_ == capacity_)
    {
        if (auto status = grow(context); !status.ok())
        {
            return status;
        }
    }
    auto& frames = memory_->frames();
    const auto reserve = context == memory::AllocationContext::atomic ? 0 : memory_->objects().reserve_frames();
    auto frame = frames.allocate(*pages_, reserve);
    if (!frame)
    {
        return frame.status();
    }
    auto* descriptor = frames.descriptor(frame.value());
    descriptor->kind = static_cast<u8>(memory::PageKind::page_cache);
    descriptor->references = static_cast<u32>(index); // Low bits, for diagnostics only.
    auto* bytes = reinterpret_cast<std::byte*>(frame.value().address);
    bulk::fill(bytes, 0, frames.page_size());
    const usize at = position(index);
    for (usize i = count_; i > at; --i)
    {
        entries_[i] = entries_[i - 1];
    }
    entries_[at] = {index, frame.value()};
    ++count_;
    account_pages(frames, 1);
    return frame;
}

Status FilePageCache::discard_fill(u64 index)
{
    const auto at = position(index);
    if (at == count_ || entries_[at].index != index)
    {
        return Status::not_found();
    }
    auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
    if (!descriptor || descriptor->pins || descriptor->flags)
    {
        return Status::busy("file page is already in use");
    }
    return remove_at(at);
}

Status FilePageCache::mark_uptodate(u64 index)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor)
    {
        return Status::not_found("file page is not cached");
    }
    descriptor->flags |= uptodate_flag;
    return Status::success();
}

Status FilePageCache::mark_dirty(u64 index)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor)
    {
        return Status::not_found("file page is not cached");
    }
    if (!(descriptor->flags & uptodate_flag))
    {
        return Status::invalid_argument("only an uptodate page can become dirty");
    }
    if (!(descriptor->flags & dirty_flag))
    {
        account_dirty(memory_->frames(), 1);
    }
    descriptor->flags = static_cast<u8>((descriptor->flags | dirty_flag) & ~submitted_flag);
    return Status::success();
}

bool FilePageCache::read_resident(usize offset, std::span<std::byte> out) const
{
    constexpr usize page = 4096;
    const usize first = offset / page;
    const usize count = (offset % page + out.size() + page - 1) / page;
    const usize at = position(first);
    // A sorted index with unique keys cannot have a hole between these endpoints.
    if (!count || count > count_ - at || entries_[at].index != first
        || entries_[at + count - 1].index != first + count - 1)
    {
        return false;
    }
    OK_PATH_COUNT(page_lookups);
    OK_PATH_COUNT(range_reads);
    usize within = offset % page;
    for (usize i = 0; i < count;)
    {
        const auto start = entries_[at + i++].frame.address;
        usize bytes = page;
        while (i < count && entries_[at + i].frame.address == start + bytes)
        {
            bytes += page;
            ++i;
        }
        const auto length = out.size() < bytes - within ? out.size() : bytes - within;
        OK_PATH_COUNT(provider_copies);
        bulk::copy(out.data(), reinterpret_cast<const void*>(start + within), length);
        within = 0;
        out = out.subspan(length);
    }
    return true;
}

Result<bool> FilePageCache::dirty_frame(const memory::PhysicalFrame& frame)
{
    auto* descriptor = memory_->frames().descriptor(frame);
    if (!descriptor || !(descriptor->flags & uptodate_flag)
        || descriptor->kind != static_cast<u8>(memory::PageKind::page_cache))
    {
        return Status::fault("invalid dirty file frame");
    }
    const bool fresh = !(descriptor->flags & dirty_flag);
    if (fresh)
    {
        account_dirty(memory_->frames(), 1);
    }
    descriptor->flags = static_cast<u8>((descriptor->flags | dirty_flag) & ~submitted_flag);
    return fresh;
}

Result<usize> FilePageCache::overwrite_resident(usize offset, std::span<const std::byte> in)
{
    constexpr usize page = 4096;
    const usize first = offset / page;
    const usize count = (offset % page + in.size() + page - 1) / page;
    const usize at = position(first);
    if (!count || count > count_ - at || entries_[at].index != first
        || entries_[at + count - 1].index != first + count - 1)
    {
        return Status::not_found();
    }
    OK_PATH_COUNT(page_lookups);
    OK_PATH_COUNT(range_writes);
    usize dirty{};
    for (usize i = 0; i < count; ++i)
    {
        auto fresh = dirty_frame(entries_[at + i].frame);
        if (!fresh)
        {
            return fresh.status();
        }
        dirty += fresh.value();
    }
    usize within = offset % page;
    for (usize i = 0; i < count;)
    {
        const auto start = entries_[at + i++].frame.address;
        usize bytes = page;
        while (i < count && entries_[at + i].frame.address == start + bytes)
        {
            bytes += page;
            ++i;
        }
        const auto length = in.size() < bytes - within ? in.size() : bytes - within;
        OK_PATH_COUNT(provider_copies);
        bulk::copy(reinterpret_cast<void*>(start + within), in.data(), length);
        within = 0;
        in = in.subspan(length);
    }
    return dirty;
}

Status FilePageCache::mark_submitted(u64 index, u8 mask)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor || !(descriptor->flags & dirty_flag))
    {
        return Status::invalid_argument("only a dirty page can be submitted");
    }
    descriptor->flags |= static_cast<u8>((mask & 15) << 2);
    return Status::success();
}

u8 FilePageCache::submitted_blocks(u64 index) const
{
    const auto* descriptor = memory_ ? state(index) : nullptr;
    return descriptor ? (descriptor->flags & submitted_flag) >> 2 : 0;
}

bool FilePageCache::submitted(u64 index) const
{
    const auto* descriptor = memory_ ? state(index) : nullptr;
    return descriptor && (descriptor->flags & submitted_flag);
}

Status FilePageCache::mark_clean(u64 index)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor)
    {
        return Status::not_found("file page is not cached");
    }
    if (descriptor->flags & dirty_flag)
    {
        account_dirty(memory_->frames(), ~uptr{0});
    }
    descriptor->flags &= static_cast<u8>(~(dirty_flag | submitted_flag));
    return Status::success();
}

Result<u64> FilePageCache::next_dirty(u64 from) const
{
    if (memory_ == nullptr)
    {
        return Status::not_initialized("page cache is not bound");
    }
    for (usize at = position(from); at < count_; ++at)
    {
        const auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
        if (descriptor && (descriptor->flags & dirty_flag))
        {
            return entries_[at].index;
        }
    }
    return Status::not_found("no dirty file page at or after the offset");
}

Status FilePageCache::pin(u64 index)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor)
    {
        return Status::not_found("file page is not cached");
    }
    if (descriptor->pins == 65535)
    {
        return Status::overflow("file page pin count exhausted");
    }
    ++descriptor->pins;
    return Status::success();
}

Status FilePageCache::unpin(u64 index)
{
    auto* descriptor = memory_ ? state(index) : nullptr;
    if (!descriptor)
    {
        return Status::not_found("file page is not cached");
    }
    if (!descriptor->pins)
    {
        return Status::invalid_argument("file page is not pinned");
    }
    --descriptor->pins;
    return Status::success();
}

Status FilePageCache::remove_at(usize at)
{
    const auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
    const bool dirty = descriptor && (descriptor->flags & dirty_flag);
    if (auto status = memory_->frames().release(entries_[at].frame, *pages_); !status.ok())
    {
        return status;
    }
    for (usize i = at + 1; i < count_; ++i)
    {
        entries_[i - 1] = entries_[i];
    }
    --count_;
    account_pages(memory_->frames(), ~uptr{0});
    if (dirty)
    {
        account_dirty(memory_->frames(), ~uptr{0});
        sched::block_traffic[smp::current_cpu()].cancelled += memory_->frames().page_size();
    }
    return Status::success();
}

Result<usize> FilePageCache::evict_clean()
{
    return evict_batch(~usize{0}, false);
}

Result<usize> FilePageCache::evict_batch(usize limit, bool age)
{
    if (memory_ == nullptr)
    {
        return Status::not_initialized("page cache is not bound");
    }
    // Compact once. Reclaim can run under an allocator's lock.
    usize retained = 0;
    Status status{};
    for (usize at = 0; at < count_; ++at)
    {
        auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
        if (age && descriptor && (descriptor->flags & recent_flag))
        {
            descriptor->flags &= static_cast<u8>(~recent_flag);
        }
        else if (
            at - retained < limit && status && descriptor && !descriptor->pins && !(descriptor->flags & dirty_flag)
        )
        {
            status = memory_->frames().release(entries_[at].frame, *pages_);
            if (status)
            {
                continue;
            }
        }
        entries_[retained++] = entries_[at];
    }
    const usize evicted = count_ - retained;
    count_ = retained;
    account_pages(memory_->frames(), uptr{0} - evicted);
    return status ? Result<usize>{evicted} : Result<usize>{status};
}

Status FilePageCache::truncate(u64 first)
{
    if (memory_ == nullptr)
    {
        return Status::not_initialized("page cache is not bound");
    }
    // Mapped or in-flight pages cannot vanish under their users.
    for (usize at = position(first); at < count_; ++at)
    {
        if (const auto* descriptor = memory_->frames().descriptor(entries_[at].frame); !descriptor || descriptor->pins)
        {
            return Status::busy("a truncated file page is pinned");
        }
    }
    while (count_ != 0 && entries_[count_ - 1].index >= first)
    {
        if (auto status = remove_at(count_ - 1); !status.ok())
        {
            return status;
        }
    }
    return Status::success();
}

Status FilePageCache::clear()
{
    if (memory_ == nullptr)
    {
        return Status::success();
    }
    for (usize at = 0; at < count_; ++at)
    {
        const auto* descriptor = memory_->frames().descriptor(entries_[at].frame);
        if (!descriptor || descriptor->pins || (descriptor->flags & dirty_flag))
        {
            return Status::busy("a cached file page is pinned or dirty");
        }
    }
    while (count_ != 0)
    {
        if (auto status = remove_at(count_ - 1); !status.ok())
        {
            return status;
        }
    }
    if (entries_ != nullptr)
    {
        if (auto status = memory_->objects().release(entries_, capacity_ * sizeof(Entry), objects_); !status.ok())
        {
            return status;
        }
        memory_->frames().unregister_cache(*this);
        entries_ = nullptr;
        capacity_ = 0;
    }
    return Status::success();
}

PageCacheAccounting FilePageCache::accounting() const
{
    PageCacheAccounting result{.pages = count_, .index_capacity = capacity_};
    for (usize at = 0; memory_ != nullptr && at < count_; ++at)
    {
        if (const auto* descriptor = memory_->frames().descriptor(entries_[at].frame))
        {
            result.uptodate += (descriptor->flags & uptodate_flag) != 0;
            result.dirty += (descriptor->flags & dirty_flag) != 0;
            result.pinned += descriptor->pins != 0;
        }
    }
    return result;
}

} // namespace ok::fs

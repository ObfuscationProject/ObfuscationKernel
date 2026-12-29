// Included in vm.cpp. No provider I/O under mm.
Status reserve_pages(Pages& pages, uptr address, usize count, u8 mode, std::span<const std::byte> image, usize start)
{
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return status;
    }
#endif
    if (auto status = pages.reserve(page_pool, pages.size() + count, true); !status)
    {
        return status;
    }
    if (auto status = page_pool.reserve_user(count); !status)
    {
        return status;
    }
    for (usize i = 0; i < count; ++i)
    {
        if (!(i % 64))
        {
            smp::rcu_checkpoint();
        }
        hw::PageMapping page{address + i * hw::page_size, 0, 0};
        page.deferred = mode;
        page.private_anonymous = (mode & hw::PageMapping::demand_zero) != 0;
        if (!image.empty())
        {
            page.image = image.data();
            page.image_start = static_cast<u16>(start);
            page.image_size =
                static_cast<u16>(image.size() < hw::page_size - start ? image.size() : hw::page_size - start);
            image = image.subspan(page.image_size);
            start = 0;
        }
        if (auto status = pages.push_back(page, {}); !status)
        {
            if (auto cancelled = page_pool.cancel_user(count - i); !cancelled)
            {
                runtime_failure = cancelled;
            }
            return status;
        }
    }
    return {};
}

namespace
{
using Mapping = hw::PageMapping;

// The linked archive outlives every address space. Cache entries are weak:
// a generation check and retain under the pool lock precede every reuse.
struct ImagePage
{
    const std::byte* bytes{};
    u16 start{}, size{};
    memory::PhysicalFrame frame{};
};

constinit std::array<ImagePage, 512> image_pages{};
constinit smp::FineLock<smp::LockRank::page_cache> image_lock{};

Result<memory::PhysicalFrame> supply(const Mapping& page, bool& hit)
{
    auto& slot = image_pages[reinterpret_cast<uptr>(page.image) / hw::page_size % image_pages.size()];
    if (page.image)
    {
        const decltype(image_lock)::Guard guard(image_lock);
        if (slot.bytes == page.image && slot.start == page.image_start && slot.size == page.image_size
            && page_pool.retain_copy(slot.frame))
        {
            hit = true;
            return slot.frame;
        }
    }
    auto frame = page_pool.commit_user();
    if (!frame)
    {
        return frame.status();
    }
    if (page.image)
    {
        auto* bytes = reinterpret_cast<std::byte*>(frame.value().address);
        for (usize i = 0; i < page.image_start; ++i)
        {
            bytes[i] = {};
        }
        copy_bytes(bytes + page.image_start, page.image, page.image_size);
        for (usize i = page.image_start + page.image_size; i < hw::page_size; ++i)
        {
            bytes[i] = {};
        }
#ifdef OK_PROCESS_COST_MODEL
        process_cost.image_bytes += page.image_size;
#endif
    }
    else
    {
        auto* words = reinterpret_cast<uptr*>(frame.value().address);
        for (usize i = 0; i < hw::page_size / sizeof(uptr); ++i)
        {
            words[i] = 0;
        }
#ifdef OK_PROCESS_COST_MODEL
        process_cost.zero_bytes += hw::page_size;
#endif
        if (page.deferred & Mapping::demand_shared)
        {
            if (auto status = page_pool.mark_shared(frame.value()); !status)
            {
                if (auto undone = page_pool.undo_commit(frame.value()); !undone)
                {
                    runtime_failure = undone;
                }
                return status;
            }
        }
    }
    return frame;
}

// Commit the faulting page first. Optional neighbours cannot consume the last
// frame before it. An executable cache miss reads exactly one page.
constexpr usize fault_batch = 8;

Result<usize> try_populate_batch(sched::ProcessResources& resources, usize first, usize limit)
{
    auto& pages = resources.native_pages;
    const auto mode = pages[first].deferred;
    const auto base = pages[first].virtual_address;
    std::array<Mapping, fault_batch> saved;
    std::array<memory::PhysicalFrame, fault_batch> frames;
    bool hit = false;
    usize count = 0;
    for (; count < fault_batch && first + count < limit; ++count)
    {
        auto& page = pages[first + count];
        if (page.virtual_address != base + count * hw::page_size || page.deferred != mode || (count && page.image))
        {
            break;
        }
        auto frame = supply(page, hit);
        if (!frame)
        {
            if (!count)
            {
                return frame.status();
            }
            break;
        }
        saved[count] = page;
        frames[count] = frame.value();
        page.physical_address = frame.value().address;
        page.deferred = 0;
        settle_access(page, mode & 7, !page.image);
    }
    if (auto status = pages.publish_slice(
            resources.native_space,
            first,
            std::span{saved}.first(count),
            std::span{frames}.first(count)
        );
        !status)
    {
        for (usize i = 0; i < count; ++i)
        {
            auto undone = hit ? page_pool.release_reference(frames[i]) : page_pool.undo_commit(frames[i]);
            if (!undone)
            {
                runtime_failure = undone;
            }
        }
        return status;
    }
    if (hit)
    {
        if (auto cancelled = page_pool.cancel_user(1); !cancelled)
        {
            runtime_failure = cancelled;
        }
    }
    else if (saved[0].image)
    {
        // Publish only after commit. Rollback needs sole ownership.
        const auto* image = saved[0].image;
        const decltype(image_lock)::Guard guard(image_lock);
        image_pages[reinterpret_cast<uptr>(image) / hw::page_size % image_pages.size()] =
            {image, saved[0].image_start, saved[0].image_size, frames[0]};
    }
    resources.mm.translations_changed();
    return count;
}

Result<usize> populate_batch(sched::ProcessResources& resources, usize first, usize limit)
{
    auto result = try_populate_batch(resources, first, limit);
    if (!result && result.status().code() == StatusCode::no_memory && first + 1 < limit
        && !resources.native_pages[first].image && runtime_failure)
    {
        return try_populate_batch(resources, first, first + 1);
    }
    return result;
}

Result<usize> populate_access(sched::ProcessResources& resources, uptr address, usize size, bool write)
{
    usize resolved = 0;
    if (!size || address < hw::user_begin || address >= hw::user_end || size > hw::user_end - address
        || resources.mm.dead)
    {
        return resolved;
    }
    auto& pages = resources.native_pages;
    const auto limit = address + size;
    auto next = address & ~uptr{hw::page_size - 1};
    usize i = record_at(pages, next);
    while (next < limit)
    {
        if (i == pages.size() || pages[i].virtual_address != next)
        {
            if (!hw::user_range(resources.native_space, next, 1, write))
            {
                break;
            }
            next += hw::page_size;
            continue;
        }
        const auto& page = pages[i];
        if (!(intended_access(page) & (write ? hw::page_write : hw::page_read)))
        {
            break;
        }
        usize step = 1;
        if (page.deferred)
        {
            auto populated = populate_batch(resources, i, pages.size());
            if (!populated)
            {
                return populated.status();
            }
            step = populated.value();
            resolved += step;
        }
        next += step * hw::page_size;
        i += step;
    }
    return resolved;
}

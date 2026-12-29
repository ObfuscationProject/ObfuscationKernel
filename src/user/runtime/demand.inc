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

ImagePage& cache_slot(const Mapping& page)
{
    return image_pages[reinterpret_cast<uptr>(page.image) / hw::page_size % image_pages.size()];
}

void cache_image(const Mapping& page, const memory::PhysicalFrame& frame)
{
    const decltype(image_lock)::Guard guard(image_lock);
    cache_slot(page) = {page.image, page.image_start, page.image_size, frame};
}

Result<memory::PhysicalFrame> supply(const Mapping& page, bool& hit, bool cache_only = false)
{
    if (page.image)
    {
        const decltype(image_lock)::Guard guard(image_lock);
        const auto& slot = cache_slot(page);
        if (slot.bytes == page.image && slot.start == page.image_start && slot.size == page.image_size
            && page_pool.retain_copy(slot.frame))
        {
            hit = true;
            return slot.frame;
        }
        if (cache_only)
        {
            return Status::not_found("uncached image neighbour");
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
        __builtin_memset(bytes, 0, page.image_start);
        copy_bytes(bytes + page.image_start, page.image, page.image_size);
        const usize end = page.image_start + page.image_size;
        __builtin_memset(bytes + end, 0, hw::page_size - end);
#ifdef OK_PROCESS_COST_MODEL
        process_cost.image_bytes += page.image_size;
#endif
    }
    else
    {
        NativePagePool::clear_pages(frame.value().address, 1);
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

void undo_supply(const memory::PhysicalFrame& frame, bool hit)
{
    if (auto status = hit ? page_pool.release_reference(frame) : page_pool.undo_commit(frame); !status)
    {
        runtime_failure = status;
    }
}

void materialize(Mapping& page, const memory::PhysicalFrame& frame)
{
    const auto access = intended_access(page);
    page.physical_address = frame.address;
    page.deferred = 0;
    settle_access(page, access, !page.image);
}
} // namespace

// Before create_space there is no live translation to update or quiesce.
Status prepare_image_range(Pages& pages, uptr address, usize bytes)
{
    if (!bytes)
    {
        return {};
    }
    if (pages.published() || address >= hw::user_end || bytes > hw::user_end - address)
    {
        return Status::invalid_argument("invalid ELF startup range");
    }
    const auto end = address + bytes;
    address &= ~uptr{hw::page_size - 1};
    for (usize i = record_at(pages, address); address < end; ++i, address += hw::page_size)
    {
        if (i == pages.size() || pages[i].virtual_address != address)
        {
            return Status::fault("missing ELF startup page");
        }
        auto page = pages[i];
        if (!page.deferred)
        {
            continue;
        }
        smp::rcu_checkpoint();
        bool hit{};
        auto frame = supply(page, hit);
        if (!frame)
        {
            return frame.status();
        }
        materialize(page, frame.value());
        if (auto status = pages.replace(i, page, frame.value()); !status)
        {
            undo_supply(frame.value(), hit);
            return status;
        }
        if (hit)
        {
            if (auto status = page_pool.cancel_user(1); !status)
            {
                return status;
            }
        }
        else if (page.image)
        {
            cache_image(page, frame.value());
        }
    }
    return {};
}

namespace
{
constexpr usize fault_batch = 8;
constexpr usize image_window = 16, image_ahead = 4;

// The required frame comes first. A single undo log covers both directions.
template <bool Image>
Result<usize> try_populate_batch(sched::ProcessResources& resources, usize first, usize limit, bool single)
{
    auto& pages = resources.native_pages;
    const auto mode = pages[first].deferred;
    const auto base = pages[first].virtual_address;
    constexpr usize batch = Image ? image_window : fault_batch;
    constexpr usize center = Image ? image_window / 2 : 0;
    std::array<Mapping, center + batch> saved;
    std::array<memory::PhysicalFrame, center + batch> frames;
    std::array<bool, center + batch> hits{};
    auto take = [&](usize index, usize slot, bool cache_only) -> Status
    {
        auto& page = pages[index];
        auto frame = supply(page, hits[slot], cache_only);
        if (!frame)
        {
            return frame.status();
        }
        saved[slot] = page;
        frames[slot] = frame.value();
        materialize(page, frame.value());
        return {};
    };
    if (auto status = take(first, center, false); !status)
    {
        return status;
    }
    usize left = center, right = center + 1;
    if constexpr (Image)
    {
        while (!single && left && first > center - left)
        {
            const auto index = first - (center - left) - 1;
            const auto& page = pages[index];
            const auto span = (center - left + 2) * hw::page_size;
            if (page.deferred != mode || page.virtual_address + span != base + hw::page_size
                || page.image + page.image_size != pages[index + 1].image
                || !resources.memory.contains(page.virtual_address, span) || !take(index, left - 1, true))
            {
                break;
            }
            --left;
        }
    }
    for (; !single && right - left < batch && first + right - center < limit; ++right)
    {
        const auto index = first + right - center;
        const auto& page = pages[index];
        if (page.virtual_address != base + (right - center) * hw::page_size || page.deferred != mode)
        {
            break;
        }
        if constexpr (Image)
        {
            const auto& previous = pages[index - 1];
            if (previous.image + previous.image_size != page.image
                || !resources.memory.contains(base, (right - center + 1) * hw::page_size))
            {
                break;
            }
        }
        if (!take(index, right, Image && (hits[center] || right - center >= image_ahead)))
        {
            break;
        }
    }
    if (auto status = pages.publish_slice(
            resources.native_space,
            first - (center - left),
            std::span{saved}.subspan(left, right - left),
            std::span{frames}.subspan(left, right - left)
        );
        !status)
    {
        for (usize i = left; i < right; ++i)
        {
            undo_supply(frames[i], hits[i]);
        }
        return status;
    }
    if constexpr (Image)
    {
        // Only committed frames may escape to the cache. Rollback needs sole ownership.
        usize retained = 0;
        for (usize i = left; i < right; ++i)
        {
            if (hits[i])
            {
                ++retained;
            }
            else
            {
                cache_image(saved[i], frames[i]);
            }
        }
        if (retained)
        {
            if (auto status = page_pool.cancel_user(retained); !status)
            {
                runtime_failure = status;
            }
        }
    }
    resources.mm.translations_changed();
    // The access walker advances only over the forward part of the window.
    return right - center;
}

Result<usize> populate_batch(sched::ProcessResources& resources, usize first, usize limit)
{
#ifdef OK_MEMORY_PRESSURE
    if (resources.native_pages[first].packed())
    {
        return restore_block(resources, first);
    }
#endif
    const bool image = resources.native_pages[first].image != nullptr;
    auto attempt = [&](bool single)
    {
        return image ? try_populate_batch<true>(resources, first, limit, single)
                     : try_populate_batch<false>(resources, first, limit, single);
    };
    auto result = attempt(false);
    if (!result && result.status().code() == StatusCode::no_memory && (first + 1 < limit || (image && first))
        && runtime_failure)
    {
        return attempt(true);
    }
    return result;
}

Result<usize> populate_access(
    sched::ProcessResources& resources,
    uptr address,
    usize size,
    bool write,
    bool fault = false
)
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
#ifdef OK_MEMORY_PRESSURE
        if (page.sampled_access)
        {
            if (auto status = restore_sample(resources, i); !status)
            {
                return status;
            }
            pages[i].recent = true;
            ++resolved;
        }
        else if (fault && page.aged && page.flags)
        {
            // Software-managed AF/A may fault on a cleared reference bit.
            if (auto status = hw::remap(resources.native_space, page); !status)
            {
                return status;
            }
            pages[i].aged = false;
            pages[i].recent = true;
            resources.mm.translations_changed();
            ++resolved;
        }
#endif
        if (page.deferred)
        {
            // Only hardware faults may read ahead. A kernel copy may have
            // stopped at EOF or just before an inaccessible buffer.
            const auto remaining = 1 + (limit - next - 1) / hw::page_size;
            const auto end = !fault && remaining < pages.size() - i ? i + remaining : pages.size();
            auto populated = !fault && page.image ? try_populate_batch<true>(resources, i, end, true)
                                                  : populate_batch(resources, i, end);
            if (!populated)
            {
                return populated.status();
            }
#ifdef OK_MEMORY_PRESSURE
            pages[i].recent = true;
#endif
            step = populated.value();
            resolved += step;
        }
        next += step * hw::page_size;
        i += step;
    }
    return resolved;
}

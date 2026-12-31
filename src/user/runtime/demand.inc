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

constinit ImageCache image_pages{};

// Cold segment records borrow the segment's promise. The one-based page
// distinguishes them from ordinary anonymous demand_shared records.
bool cold_segment(const Mapping& page)
{
    return (page.deferred & Mapping::demand_shared) && page.shm_page;
}

Result<memory::PhysicalFrame> segment_frame(u16 slot, usize index)
{
    auto& service = ipc::sysv::objects;
    const ipc::sysv::Service::Lock::Guard guard(service.lock);
    // A pending attach or a live attachment under mm keeps the slot stable.
    auto& segment = service.segments.slots[slot];
    return shared_files.page(segment.file, index, &segment.resident);
}

Result<memory::PhysicalFrame> supply(const Mapping& page, bool& hit, bool cache_only = false)
{
    if (page.image)
    {
        if (auto frame = image_pages.retain(page, page_pool))
        {
            hit = true;
            return *frame;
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
            image_pages.remember(page, frame.value());
        }
    }
    return {};
}

namespace
{
constexpr usize fault_batch = NativePagePool::commit_limit;
constexpr usize image_window = 16, image_ahead = 4;

Result<usize> populate_zero(sched::ProcessResources& resources, usize first, usize limit)
{
    auto& pages = resources.native_pages;
    const auto base = pages[first].virtual_address;
    const auto mode = pages[first].deferred;
    usize count = 1;
    while (count < fault_batch && first + count < limit)
    {
        const auto& next = pages[first + count];
        if (next.virtual_address != base + count * hw::page_size || next.deferred != mode || !next.reservation()
            || cold_segment(next))
        {
            break;
        }
        ++count;
    }
    std::array<memory::PhysicalFrame, fault_batch> frames;
    std::array<Mapping, fault_batch> saved;
    auto committed = page_pool.commit_user(std::span{frames}.first(count), mode & Mapping::demand_shared);
    if (!committed)
    {
        return committed.status();
    }
    count = committed.value();
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.zero_batches;
    process_cost.zero_bytes += count * hw::page_size;
#endif
    for (usize i = 0; i < count;)
    {
        const auto start = i;
        do
        {
            auto& page = pages[first + i];
            saved[i] = page;
            materialize(page, frames[i]);
            ++i;
        } while (i < count && frames[i].address == frames[i - 1].address + hw::page_size);
        NativePagePool::clear_pages(frames[start].address, i - start);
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
            undo_supply(frames[i], false);
        }
        return status;
    }
    resources.mm.translations_changed();
    return count;
}

// The required frame comes first. A single undo log covers both directions.
Result<usize> populate_image(sched::ProcessResources& resources, usize first, usize limit, bool single)
{
    auto& pages = resources.native_pages;
    const auto mode = pages[first].deferred;
    const auto base = pages[first].virtual_address;
    constexpr usize batch = image_window;
    constexpr usize center = image_window / 2;
    std::array<Mapping, center + batch> saved;
    std::array<memory::PhysicalFrame, center + batch> frames;
    std::array<bool, center + batch> hits{};
    const auto* area = resources.memory.area(resources.memory.first_ending_after(base));
    const auto adjacent = [&](usize a, usize b)
    {
        const auto& before = pages[a];
        const auto& after = pages[b];
        return before.image && after.image && before.virtual_address + hw::page_size == after.virtual_address
               && before.image + before.image_size == after.image && area
               && area->contains(before.virtual_address, 2 * hw::page_size);
    };
    usize left = center, right = center + 1;
    // A warm fault can validate and retain the entire window in one visit.
    const auto warm = [&]
    {
        if (!image_pages.window(
                [&](auto lookup)
                {
                    const auto hit = [&](usize slot)
                    {
                        const auto& page = pages[first + slot - center];
                        return page.deferred == mode && lookup(page, frames[slot]);
                    };
                    if (!hit(center))
                    {
                        return false;
                    }
                    while (left && first + left > center && adjacent(first + left - center - 1, first + left - center)
                           && hit(left - 1))
                    {
                        --left;
                    }
                    while (right - left < batch && first + right - center < limit
                           && adjacent(first + right - center - 1, first + right - center) && hit(right))
                    {
                        ++right;
                    }
                    return true;
                }
            ))
        {
            return false;
        }
        const auto tokens = std::span{frames}.subspan(left, right - left);
        auto retained = page_pool.fork_private(tokens);
        if (!retained || !retained.value())
        {
            return false;
        }
        right = left + retained.value();
        if (right <= center)
        {
            // A stale weak entry interrupted the prefix before the fault.
            for (usize i = left; i < right; ++i)
            {
                undo_supply(frames[i], true);
            }
            return false;
        }
#ifdef OK_PROCESS_COST_MODEL
        ++process_cost.image_batches;
        process_cost.image_hits += retained.value();
#endif
        return true;
    };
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
    if (!single && warm())
    {
        for (usize i = left; i < right; ++i)
        {
            auto& page = pages[first + i - center];
            saved[i] = page;
            hits[i] = true;
            materialize(page, frames[i]);
        }
    }
    else
    {
        left = center;
        right = center + 1;
        if (auto status = take(first, center, false); !status)
        {
            return status;
        }
        while (!single && left && first + left > center)
        {
            const auto index = first + left - center - 1;
            if (pages[index].deferred != mode || !adjacent(index, index + 1) || !take(index, left - 1, true))
            {
                break;
            }
            --left;
        }
        for (; !single && right - left < batch && first + right - center < limit; ++right)
        {
            const auto index = first + right - center;
            if (pages[index].deferred != mode || !adjacent(index - 1, index)
                || !take(index, right, hits[center] || right - center >= image_ahead))
            {
                break;
            }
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
                image_pages.remember(saved[i], frames[i]);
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
    auto& pages = resources.native_pages;
    if (pages[first].guarded())
    {
        return Status::fault("guarded anonymous page");
    }
    if (cold_segment(pages[first]))
    {
        const auto saved = pages[first];
        auto frame = segment_frame(saved.shm_slot, saved.shm_page - 1);
        if (!frame)
        {
            return frame.status();
        }
        if (auto status = shared_files.retain_alias(frame.value()); !status)
        {
            return status;
        }
        materialize(pages[first], frame.value());
        if (auto status = pages.publish_slice(resources.native_space, first, {&saved, 1}, {&frame.value(), 1}); !status)
        {
            if (auto released = shared_files.release_alias(frame.value()); !released)
            {
                runtime_failure = released;
            }
            return status;
        }
        resources.mm.translations_changed();
        return usize{1};
    }
    const bool image = pages[first].image != nullptr;
    auto attempt = [&](bool single)
    {
        return image ? populate_image(resources, first, limit, single)
                     : populate_zero(resources, first, single ? first + 1 : limit);
    };
    auto result = attempt(false);
    if (!result && result.status().code() == StatusCode::no_memory && (first + 1 < limit || (image && first))
        && runtime_failure)
    {
        return attempt(true);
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
#endif
        if (page.deferred)
        {
            // Only hardware faults may read ahead. A kernel copy may have
            // stopped at EOF or just before an inaccessible buffer.
            const auto remaining = 1 + (limit - next - 1) / hw::page_size;
            const auto end = remaining < pages.size() - i ? i + remaining : pages.size();
            auto populated = page.image ? populate_image(resources, i, end, true) : populate_batch(resources, i, end);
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

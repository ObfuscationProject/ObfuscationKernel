#include "ok/memory/kernel_mappings.hpp"

namespace ok::memory
{

Status KernelMappings::bind(ModuleMemory& memory)
{
    if (!memory.bound())
    {
        return Status::not_initialized("kernel mappings need bound module memory");
    }
    Guard guard(lock_);
    for (const auto& record : records_)
    {
        if (record.state != RecordState::free)
        {
            return Status::busy("kernel mappings are rebound while mappings exist");
        }
    }
    memory_ = &memory;
    return Status::success();
}

Status KernelMappings::valid_slot(usize slot) const
{
    if (slot >= module_memory_slots)
    {
        return Status::invalid_argument("module slot is out of range");
    }
    if (!bound())
    {
        return Status::not_initialized("kernel mappings are not bound");
    }
    return Status::success();
}

Status KernelMappings::open(usize slot)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (!clean(slot))
    {
        return Status::busy("module slot still holds kernel mappings");
    }
    return Status::success();
}

bool KernelMappings::clean(usize slot) const
{
    if (slot >= module_memory_slots)
    {
        return false;
    }
    Guard guard(lock_);
    for (const auto& record : records_)
    {
        if (record.state == RecordState::live && record.slot == slot)
        {
            return false;
        }
    }
    return true;
}

KernelMappingUsage KernelMappings::usage(usize slot) const
{
    KernelMappingUsage usage{};
    Guard guard(lock_);
    for (const auto& record : records_)
    {
        if (record.state == RecordState::live && record.slot == slot)
        {
            ++usage.mappings;
            usage.pages += record.pages;
        }
    }
    return usage;
}

KernelWindowState KernelMappings::state() const
{
    KernelWindowState state{};
    Guard guard(lock_);
    state.prepared = prepared_;
    state.window = window_;
    state.shootdowns = shootdowns_;
    for (const auto& record : records_)
    {
        if (record.state == RecordState::live)
        {
            ++state.live;
        }
        else if (record.state == RecordState::retiring)
        {
            ++state.retiring;
        }
        else
        {
            continue;
        }
        if (record.windowed)
        {
            state.used_pages += record.pages + 1;
        }
    }
    return state;
}

Result<usize> KernelMappings::reserve_locked(usize slot, usize pages, bool windowed)
{
    usize index = records_.size();
    for (usize i = 0; i < records_.size(); ++i)
    {
        if (records_[i].state == RecordState::free)
        {
            index = i;
            break;
        }
    }
    if (index == records_.size())
    {
        return Status::overflow("kernel mapping records are exhausted");
    }
    auto& record = records_[index];
    if (windowed)
    {
        // First fit for the pages and their guard page, from the hint, wrapping once.
        const usize total = window_.pages;
        const usize need = pages + 1;
        if (need > total)
        {
            return Status::overflow("kernel mapping window is too small");
        }
        const auto used = [&](usize page) { return (bitmap_[page / 64] >> (page % 64)) & 1; };
        usize start = hint_ < total ? hint_ : 0;
        usize scanned = 0;
        usize found = total;
        while (scanned < total)
        {
            if (start + need > total)
            {
                scanned += total - start;
                start = 0;
                continue;
            }
            usize run = 0;
            while (run < need && !used(start + run))
            {
                ++run;
            }
            if (run == need)
            {
                found = start;
                break;
            }
            scanned += run + 1;
            start += run + 1;
        }
        if (found == total)
        {
            return Status::overflow("kernel mapping window has no free run");
        }
        for (usize page = found; page < found + need; ++page)
        {
            bitmap_[page / 64] |= u64{1} << (page % 64);
        }
        hint_ = found + need;
        record.first = found;
    }
    record.state = RecordState::live;
    record.slot = static_cast<u16>(slot);
    record.windowed = windowed;
    record.pages = pages;
    // Not yet published: generation 0 names nothing.
    record.generation = 0;
    return index;
}

void KernelMappings::release_locked(Record& record)
{
    if (record.windowed)
    {
        for (usize page = record.first; page < record.first + record.pages + 1; ++page)
        {
            bitmap_[page / 64] &= ~(u64{1} << (page % 64));
        }
    }
    record = {};
}

Result<KernelMapping> KernelMappings::publish_locked(
    usize index,
    usize slot,
    MappingKind kind,
    MappingAttribute granted,
    uptr address,
    usize size,
    u64 physical
)
{
    auto& record = records_[index];
    record.kind = kind;
    record.granted = granted;
    record.slot = static_cast<u16>(slot);
    record.address = address;
    record.physical = physical;
    record.generation = next_generation_++;
    if (next_generation_ == 0)
    {
        next_generation_ = 1;
    }
    return KernelMapping{address, size, granted, kind, static_cast<u16>(index), record.generation};
}

KernelMappings::Record* KernelMappings::live_record(usize slot, const KernelMapping& mapping)
{
    if (mapping.record >= records_.size() || mapping.generation == 0)
    {
        return nullptr;
    }
    auto& record = records_[mapping.record];
    if (record.state != RecordState::live || record.generation != mapping.generation || record.slot != slot
        || record.address != mapping.address || record.kind != mapping.kind)
    {
        return nullptr;
    }
    return &record;
}

bool KernelMappings::overlaps_ram(u64 physical, usize size) const
{
    const auto* frames = memory_->frames();
    const u64 page = frames->page_size();
    const u64 last = physical + (size - 1);
    for (const auto& range : frames->ranges())
    {
        const u64 begin = direct_to_physical(range.base, memory_->direct_offset());
        const u64 end = begin + range.count * page - 1;
        if (range.count != 0 && physical <= end && last >= begin)
        {
            return true;
        }
    }
    return false;
}

} // namespace ok::memory

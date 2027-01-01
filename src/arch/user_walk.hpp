#pragma once

#if defined(OK_ARCH_SMP_START)
#include "ok/arch/bytes.hpp"
#include "ok/arch/execution.hpp"
#include "ok/smp/bringup.hpp"

#include <concepts>

namespace ok::arch::execution
{
// Captured from a single leaf load. A concurrent writer may revoke it
// before the next load but cannot reclaim the frame until this window ends.
struct Translation
{
    uptr frame{};
    unsigned flags{};
};

template <typename Walk>
concept PageWalk = requires(Walk walk, const AddressSpace& space, uptr address) {
    { walk(space, address) } -> std::same_as<Translation>;
};

template <PageWalk Walk>
inline uptr resolve_word(const AddressSpace& space, uptr address, bool write, Walk walk)
{
    if (address < user_begin || address >= user_end)
    {
        return 0;
    }
    const auto page = walk(space, address);
    return page.flags & (write ? page_write : page_read) ? page.frame + address % page_size : 0;
}

template <PageWalk Walk, typename Visit>
inline bool walk_range(const AddressSpace& space, uptr address, usize size, bool write, Walk walk, Visit visit)
{
    if (size && (address < user_begin || address >= user_end || size > user_end - address))
    {
        return false;
    }
    while (size)
    {
        const auto physical = resolve_word(space, address, write, walk);
        if (!physical)
        {
            return false;
        }
        const auto room = page_size - address % page_size;
        const auto count = size < room ? size : room;
        visit(reinterpret_cast<std::byte*>(physical), count);
        address += count;
        size -= count;
    }
    return true;
}

template <bool Write, PageWalk Walk>
Status transfer(const AddressSpace& space, uptr address, auto* buffer, usize size, Walk walk)
{
    const smp::KernelWindow window(space.root);
    // Preflight the full range. A writer can still revoke an individual
    // leaf before the second walk, so validate permissions again as we copy.
    if ((!buffer && size) || !user_range(space, address, size, Write))
    {
        return Status::fault("invalid user copy range");
    }
    auto copy = [&](std::byte* mapped, usize length)
    {
        if constexpr (Write)
        {
            bulk::move(mapped, buffer, length);
        }
        else
        {
            bulk::move(buffer, mapped, length);
        }
        buffer += length;
    };
    if (!walk_range(space, address, size, Write, walk, copy))
    {
        return Status::fault("user translation is absent or lacks access");
    }
    return {};
}

// The selected backend supplies the slot lookup and leaf decoder.
static bool live_space(const AddressSpace& space);
static Translation translation(const AddressSpace& space, uptr address);

bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    const smp::KernelWindow window(space.root);
    if (!size)
    {
        return live_space(space);
    }
    return walk_range(space, address, size, write, translation, [](std::byte*, usize) {});
}

Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size)
{
    return transfer<false>(space, source, static_cast<std::byte*>(destination), size, translation);
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    return transfer<true>(space, destination, static_cast<const std::byte*>(source), size, translation);
}

Result<u32*> user_word(const AddressSpace& space, uptr address, bool write)
{
    const smp::KernelWindow window(space.root);
    if (address % sizeof(u32))
    {
        return Status::invalid_argument("user word is misaligned");
    }
    if (auto word = resolve_word(space, address, write, translation))
    {
        return reinterpret_cast<u32*>(word);
    }
    return Status::fault("user word is not mapped with the requested access");
}
} // namespace ok::arch::execution
#endif

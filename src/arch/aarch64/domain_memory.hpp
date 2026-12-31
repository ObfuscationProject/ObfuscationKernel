#pragma once

#include "../../domain/network.hpp"
#include "../../domain/window.hpp"

namespace ok::domain::arm
{
// Same 39-bit TTBR0 and normal-memory attribute as native EL1.
struct Translation
{
    static constexpr u64 rx = (u64{1} << 54) | 0xf87;
    static constexpr u64 ro = (u64{3} << 53) | 0xf87;
    static constexpr u64 rw = (u64{3} << 53) | 0xf07;

    // MAIR entry 2 is non-cacheable memory, entry 3 is device memory (execution.cpp).
    static constexpr u64 leaf(u64 address, Access access)
    {
        return address
               | (access == Access::code        ? rx
                  : access == Access::constant  ? ro
                  : access == Access::device    ? (u64{3} << 53) | 0xc0f
                  : access == Access::combining ? (u64{3} << 53) | 0xf0b
                                                : rw);
    }

    Window<leaf, 3> driver{};
    Window<leaf, 3, LL_VIEW_BASE> views{};
    Table view_directory{}, root{}, directory{}, leaves[3]{};
    usize used{};

    bool map(uptr va, uptr pa, u64 flags)
    {
        if ((va >> 30) != 1 || ((va | pa) & (LL_PAGE - 1)))
        {
            return false;
        }
        auto& branch = directory.entries[(va >> 21) & 511];
        if (!branch)
        {
            if (used == 3)
            {
                return false;
            }
            branch = reinterpret_cast<uptr>(&leaves[used++]) | 3;
        }
        auto& leaf = reinterpret_cast<Table*>(branch & ~u64{3})->entries[(va >> 12) & 511];
        if (leaf)
        {
            return false;
        }
        leaf = pa | flags;
        return true;
    }

    template <class Backing>
    bool initialize(Backing& storage, uptr code, uptr trap)
    {
        root.entries[1] = reinterpret_cast<uptr>(&directory) | 3;
        if constexpr (!std::same_as<Backing, NetStorage>)
        {
            driver.initialize(storage.tables);
            root.entries[LL_PCI_HEAP_BASE >> 30] = driver.link();
            views.initialize({&view_directory, 1});
            root.entries[LL_VIEW_BASE >> 30] = views.link();
            if (!map(LL_PCI_RUNS_BASE, reinterpret_cast<uptr>(storage.bus), ro))
            {
                return false;
            }
        }
        const auto region = [&](uptr va, const void* base, usize size, Access access)
        {
            if (va >= LL_PCI_HEAP_BASE)
            {
                return driver.map(va, reinterpret_cast<uptr>(base), size / LL_PAGE, access);
            }
            const u64 flags = leaf(0, access);
            for (usize i = 0; i < size; i += LL_PAGE)
            {
                if (!map(va + i, reinterpret_cast<uptr>(base) + i, flags))
                {
                    return false;
                }
            }
            return true;
        };
        return map_domain(storage, region) && map(code, code, rx) && map(trap, trap, rw)
               && !leaves[0].entries[(LL_STACK_BASE - LL_CODE_BASE) / LL_PAGE - 1];
    }

    void permissions(NetStorage& storage, u32 mask)
    {
        for (u32 i = 0; i < 2 * LL_NET_COUNT; ++i)
        {
            leaves[0].entries[(LL_NET_DMA - LL_CODE_BASE) / LL_PAGE + i] =
                mask & (1u << i) ? reinterpret_cast<uptr>(storage.buffers[i]) | rw : 0;
        }
    }
};
} // namespace ok::domain::arm

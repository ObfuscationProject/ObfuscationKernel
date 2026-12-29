#pragma once

#include "../../domain/network.hpp"

namespace ok::domain::arm
{
struct alignas(LL_PAGE) Table
{
    u64 entries[512]{};
};

// Same 39-bit TTBR0 and normal-memory attribute as native EL1.
struct Translation
{
    static constexpr u64 rx = (u64{1} << 54) | 0xf87;
    static constexpr u64 rw = (u64{3} << 53) | 0xf07;
    Table root{}, directory{}, leaves[3]{};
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

    bool initialize(NetStorage& storage, uptr code, uptr trap)
    {
        root.entries[1] = reinterpret_cast<uptr>(&directory) | 3;
        const auto region = [&](uptr va, const void* base, usize size, u64 flags)
        {
            for (usize i = 0; i < size; i += LL_PAGE)
            {
                if (!map(va + i, reinterpret_cast<uptr>(base) + i, flags))
                {
                    return false;
                }
            }
            return true;
        };
        return region(LL_CODE_BASE, storage.image.text, sizeof(storage.image.text), rx)
               && region(LL_SHARED_BASE, &storage.wire, sizeof(storage.wire), rw)
               && region(LL_STACK_BASE, storage.stack, sizeof(storage.stack), rw)
               && region(LL_NET_BASE, &storage.net, sizeof(storage.net), rw) && map(code, code, rx)
               && map(trap, trap, rw) && !leaves[0].entries[(LL_STACK_BASE - LL_CODE_BASE) / LL_PAGE - 1];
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

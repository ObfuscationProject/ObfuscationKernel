#pragma once

#include "../../domain/network.hpp"
#include "../../domain/window.hpp"
#include "../x86_common/pit.hpp"

namespace ok::domain::x86
{
// The native clock leaves channel zero stopped between one-shots.
inline void start_probe_clock(auto out)
{
    constexpr u16 period = arch::x86::Pit::frequency / (1000000000u / LL_TICK_NS);
    out(0x43, 0x34);
    out(0x40, static_cast<u8>(period));
    out(0x40, period >> 8);
}

constexpr u64 address_mask = 0x000ffffffffff000ull;
constexpr u64 nx = u64{1} << 63;
constexpr u64 rx = 1, ro = nx | 1, rw = nx | 3;
constexpr uptr window = arch::pc_device_offset + 0xf0000000;

// PAT entry 4 is write combining (ok/arch/kernel_mappings.hpp).
constexpr u64 leaf(u64 address, Access access)
{
    return address
           | (access == Access::code        ? rx
              : access == Access::constant  ? ro
              : access == Access::device    ? rw | 0x18
              : access == Access::combining ? rw | 0x80
                                            : rw);
}

inline Table* table(u64 entry)
{
    return entry & address_mask ? arch::direct_pointer<Table>(entry & address_mask) : nullptr;
}

// Private roots run on CPU 0. Flush its global kernel window aliases too.
inline void flush()
{
    uptr cr4, root;
    asm volatile("mov %%cr4,%0; mov %%cr3,%1" : "=r"(cr4), "=r"(root));
    asm volatile("mov %0,%%cr4; mov %1,%%cr3; mov %2,%%cr4" ::"r"(cr4 & ~uptr{128}), "r"(root), "r"(cr4) : "memory");
}

template <void (*Invalidate)() = flush>
class Translation final
{
public:
    [[nodiscard]] uptr root() const
    {
        return arch::physical_address(&pml4_);
    }

    template <class Backing>
    bool initialize(uptr native, Backing& s)
    {
        if (!native || (native & 4095) || arch::physical_address(&s) > arch::x86::ram_size - sizeof(s))
        {
            return false;
        }
        auto* pdpt = table(table(native)->entries[511]);
        if (!pdpt || table(native)->entries[0])
        {
            return false;
        }
        direct_ = table(pdpt->entries[510]);
        devices_ = table(pdpt->entries[511]);
        if (!direct_ || !devices_)
        {
            return false;
        }
        pml4_.entries[0] = arch::physical_address(&pdpt_) | 3;
        pml4_.entries[511] = arch::physical_address(&transition_) | 3;
        transition_.entries[510] = arch::physical_address(&transition_dir_) | 3;
        pdpt_.entries[1] = arch::physical_address(&worker_dir_) | 3;
        worker_dir_.entries[0] = arch::physical_address(&worker_) | 3;
        if constexpr (std::same_as<Backing, Storage>)
        {
            storage_ = &s;
            return place(s);
        }
        else
        {
            native_ = true;
            if constexpr (std::same_as<Backing, NetStorage>)
            {
                net_ = &s;
            }
            else
            {
                driver_.initialize(s.tables);
                pdpt_.entries[LL_PCI_HEAP_BASE >> 30] = driver_.link();
                views_.initialize({&view_dir_, 1});
                pdpt_.entries[LL_VIEW_BASE >> 30] = views_.link();
                place(LL_PCI_RUNS_BASE, s.bus, sizeof(s.bus), ro);
            }
            return map_domain(
                s,
                [&](uptr va, const void* base, usize size, Access access)
                {
                    const auto address = arch::physical_address(base);
                    if (address >= arch::x86::ram_size || size > arch::x86::ram_size - address)
                    {
                        return false;
                    }
                    if (va >= LL_PCI_HEAP_BASE)
                    {
                        return driver_.map(va, address, size / LL_PAGE, access);
                    }
                    place(va, base, size, leaf(0, access));
                    return true;
                }
            );
        }
    }

    void permissions(u32 pages, bool pinned, bool writing)
    {
        for (u32 i = 0; i < LL_ARENA_PAGES; ++i)
        {
            worker_.entries[(LL_ARENA_BASE - LL_CODE_BASE) / LL_PAGE + i] =
                (pages & (1u << i)) ? arch::physical_address(storage_->arena[i]) | rw : 0;
        }
        worker_.entries[(LL_DMA_BASE - LL_CODE_BASE) / LL_PAGE] =
            pinned && writing ? arch::physical_address(&storage_->dma) | rw : 0;
    }

    void permissions(u32 mask)
    {
        for (u32 i = 0; i < 2 * LL_NET_COUNT; ++i)
        {
            worker_.entries[(LL_NET_DMA - LL_CODE_BASE) / LL_PAGE + i] =
                (mask & (1u << i)) ? arch::physical_address(net_->buffers[i]) | rw : 0;
        }
    }

    // Heap, coherent memory and registers of a PCI domain.
    [[nodiscard]] auto& driver()
    {
        return driver_;
    }

    [[nodiscard]] auto& views()
    {
        return views_;
    }

    bool share(uptr pointer, u64 access)
    {
        const auto address = pointer - arch::ram_base;
        if (address >= arch::x86::ram_size || (address & 4095) || (access == rx && !native_ && !seal(address)))
        {
            return false;
        }
        auto& pde = transition_dir_.entries[address >> 21];
        if (!pde)
        {
            if (used_ == 8)
            {
                return false;
            }
            pde = arch::physical_address(&leaves_[used_++]) | 3;
        }
        auto& pte = table(pde)->entries[(address >> 12) & 511];
        if (pte)
        {
            return false;
        }
        pte = address | access;
        return true;
    }

    // A supervisor-only UC mapping of the existing BAR. Never move the device.
    bool map(u64 address)
    {
        if ((!storage_ && !net_) || devices_->entries[window_index] || (address & 0x3fff))
        {
            return false;
        }
        for (u32 i = 0; i < 4; ++i)
        {
            mmio_.entries[i] = (address + i * LL_PAGE) | rw | 0x18;
        }
        devices_->entries[window_index] = arch::physical_address(&mmio_) | 3;
        mapped_ = true;
        Invalidate();
        return true;
    }

    bool retire()
    {
        if (mapped_)
        {
            devices_->entries[window_index] = 0;
        }
        for (usize i = 0; i < count_; ++i)
        {
            direct_->entries[split_[i].index] = split_[i].prior;
        }
        pml4_.entries[511] = pml4_.entries[0] = 0;
        Invalidate();
        __builtin_memset(static_cast<void*>(this), 0, sizeof(*this));
        return true;
    }

private:
    void place(uptr va, const void* base, usize size, u64 access)
    {
        for (usize i = 0; i < size; i += LL_PAGE)
        {
            worker_.entries[(va - LL_CODE_BASE + i) / LL_PAGE] = (arch::physical_address(base) + i) | access;
        }
    }

    bool place(Storage& s)
    {
        for (usize i = 0; i < sizeof(s.image.text); i += LL_PAGE)
        {
            if (!seal(arch::physical_address(s.image.text + i)))
            {
                return false;
            }
        }
        place(LL_CODE_BASE, s.image.text, sizeof(s.image.text), rx);
        place(LL_SHARED_BASE, &s.wire, sizeof(s.wire), rw);
        place(LL_STACK_BASE, s.stack, sizeof(s.stack), rw);
        return true;
    }

    struct Split
    {
        Table leaves;
        usize index{};
        u64 prior{};
    };

    // Replace a writable 2 MiB bootstrap alias with equivalent 4 KiB leaves,
    // then remove write permission from code before any RX publication.
    bool seal(uptr address)
    {
        const usize index = address >> 21;
        auto& pde = direct_->entries[index];
        if (pde & 128)
        {
            if (count_ == 3 || (pde & ~u64{0x60}) != ((index << 21) | 0x83))
            {
                return false;
            }
            auto& split = split_[count_++];
            split.index = index;
            split.prior = pde;
            for (usize i = 0; i < 512; ++i)
            {
                split.leaves.entries[i] = (index << 21) | (i << 12) | 3;
            }
            pde = arch::physical_address(&split.leaves) | 3;
        }
        for (usize i = 0; i < count_; ++i)
        {
            if (split_[i].index == index)
            {
                split_[i].leaves.entries[(address >> 12) & 511] = address | rx;
                return true;
            }
        }
        return false;
    }

    static constexpr usize window_index = (window >> 21) & 511;
    Table pml4_, pdpt_, worker_dir_, worker_, transition_, transition_dir_, leaves_[8], mmio_;
    Table* direct_{};
    Table* devices_{};
    Table view_dir_;
    Window<leaf, 3> driver_{};
    Window<leaf, 3, LL_VIEW_BASE> views_{};
    Storage* storage_{};
    NetStorage* net_{};
    Split split_[3]{};
    usize count_{}, used_{};
    bool mapped_{}, native_{};
};
} // namespace ok::domain::x86

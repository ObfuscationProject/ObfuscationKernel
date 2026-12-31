#pragma once

#include "image.hpp"
#include "liblinux/pci.h"

#include <concepts>

namespace ok::domain
{
constexpr usize page_count(usize bytes)
{
    return (bytes + LL_PAGE - 1) / LL_PAGE;
}

struct alignas(LL_PAGE) Table
{
    u64 entries[512]{};
};

// The heap comes in runs, each contiguous for a device. Neighbours may be apart.
inline constexpr usize heap_run = LL_PCI_RUN, heap_run_pages = heap_run / LL_PAGE;

// What every domain has. The driver's own memory is only named here. Region is what it shares
// with the kernel for its service, and has a text for messages.
template <class Region>
struct alignas(LL_PAGE) DomainStorage
{
    alignas(LL_PAGE) ll_exchange wire{};
    alignas(LL_PAGE) Region region{};
    alignas(LL_PAGE) u8 stack[LL_STACK_TOP - LL_STACK_BASE]{};
    // Never mapped for the driver.
    alignas(LL_PAGE) Program program{};
    std::array<u8*, LL_PCI_HEAP_PAGES / heap_run_pages> heap{};
    usize runs{};
    uptr heap_base{};

    [[nodiscard]] usize heap_pages() const
    {
        return runs * heap_run_pages;
    }

    // Everything a generation wrote. The memory itself stays for the next one.
    void clear()
    {
        __builtin_memset(static_cast<void*>(this), 0, offsetof(DomainStorage, program));
        __builtin_memset(program.file, 0, program.capacity);
        program = {.file = program.file, .capacity = program.capacity};
        for (usize i = 0; i < runs; ++i)
        {
            __builtin_memset(heap[i], 0, heap_run);
        }
    }
};

static_assert(sizeof(DomainStorage<ll_net>) == 13 * LL_PAGE && LL_NET_BASE >= LL_STACK_TOP);
static_assert(LL_NET_BASE + sizeof(ll_net) <= LL_NET_DMA);
// One private page table holds everything but a PCI domain's heap and device memory.
static_assert(LL_PCI_RUNS_BASE + LL_PAGE <= LL_CODE_BASE + 512 * LL_PAGE);
static_assert(LL_IMAGE_BASE + LL_PCI_IMAGE_PAGES * LL_PAGE <= LL_PCI_RUNS_BASE);

enum class Access : u8
{
    code,
    constant,
    data,
    device,
    combining
};

// Calls map(address, backing, size, access) for each part of a domain that is always mapped.
template <class Region, class Map>
bool map_domain(const DomainStorage<Region>& s, Map&& map)
{
    const auto& p = s.program;
    const auto part = [&](usize from, usize to, Access access)
    { return map(LL_IMAGE_BASE + from, p.image() + from, to - from, access); };
    if (!part(0, p.text, Access::code) || !part(p.text, p.rodata, Access::constant)
        || !part(p.rodata, p.data, Access::data) || !map(LL_SHARED_BASE, &s.wire, sizeof(s.wire), Access::data)
        || !map(LL_STACK_BASE, s.stack, sizeof(s.stack), Access::data)
        || !map(LL_NET_BASE, &s.region, sizeof(s.region), Access::data))
    {
        return false;
    }
    for (usize i = 0; i < s.runs; ++i)
    {
        if (!map(s.heap_base + i * heap_run, s.heap[i], heap_run, Access::data))
        {
            return false;
        }
    }
    return true;
}
} // namespace ok::domain

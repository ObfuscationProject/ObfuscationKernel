#pragma once

#include "ok/arch/bytes.hpp"

#include <array>

namespace ok::bulk
{
// A caller owns the live range and limits count to one revolution.
template <class Ring, class Work>
constexpr void runs(Ring& ring, usize start, usize count, Work work)
{
    static_assert(sizeof(ring[0]) == 1);
    const auto first = ring.size() - start;
    if (count)
    {
        work(ring.data() + start, 0, count < first ? count : first);
    }
    if (count > first)
    {
        work(ring.data(), first, count - first);
    }
}

inline void ring_read(const auto& ring, usize start, std::byte* out, usize count)
{
    runs(ring, start, count, [&](const auto* from, usize at, usize length) { copy(out + at, from, length); });
}

inline void ring_write(auto& ring, usize start, const std::byte* in, usize count)
{
    runs(ring, start, count, [&](auto* to, usize at, usize length) { copy(to, in + at, length); });
}

inline void ring_zero(auto& ring, usize start, usize count)
{
    runs(ring, start, count, [](auto* to, usize, usize length) { fill(to, 0, length); });
}
} // namespace ok::bulk

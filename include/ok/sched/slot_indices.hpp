#pragma once
#include "ok/core/types.hpp"

namespace ok::sched
{
// Snapshot of a 64-slot table, in slot order.
class SlotIndices
{
public:
    constexpr explicit SlotIndices(u64 bits = 0)
        : bits_(bits)
    {
    }

    constexpr SlotIndices begin() const
    {
        return *this;
    }

    constexpr SlotIndices end() const
    {
        return SlotIndices{};
    }

    constexpr bool operator==(const SlotIndices&) const = default;

    constexpr SlotIndices& operator++()
    {
        bits_ &= bits_ - 1;
        return *this;
    }

    constexpr usize operator*() const
    {
        // Some profiles lack both a trailing-zero instruction and its runtime helper.
        u32 word = static_cast<u32>(bits_);
        usize index = 0;
        if (!word)
        {
            word = static_cast<u32>(bits_ >> 32);
            index = 32;
        }
        for (u32 width = 16; width; width /= 2)
        {
            if (!(word & ((u32{1} << width) - 1)))
            {
                word >>= width;
                index += width;
            }
        }
        return index;
    }

    [[nodiscard]] constexpr SlotIndices from(usize first) const
    {
        return SlotIndices{first < 64 ? bits_ & (~u64{} << first) : 0};
    }

    [[nodiscard]] constexpr SlotIndices before(usize limit) const
    {
        return SlotIndices{limit < 64 ? bits_ & ((u64{1} << limit) - 1) : bits_};
    }

    [[nodiscard]] constexpr bool full() const
    {
        return bits_ == ~u64{};
    }

private:
    u64 bits_{};
};
} // namespace ok::sched

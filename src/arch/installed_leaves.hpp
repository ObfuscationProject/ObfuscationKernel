#pragma once

#include "ok/core/lowest_bit.hpp"

#include <array>

namespace ok::arch::execution
{
// A leaf table stays installed even after its last mapping goes away.
// Record the directory slot when linking it, including on partial builds.
template <usize First = 0, usize Count = 512>
class InstalledLeaves
{
    static_assert(Count && Count <= 1024);
    std::array<u32, (Count + 31) / 32> words_{};
    u32 occupied_{};
    usize count_{};

public:
    void add(usize index)
    {
        const auto offset = index - First;
        auto& word = words_[offset / 32];
        const auto bit = u32{1} << (offset % 32);
        count_ += !(word & bit);
        word |= bit;
        occupied_ |= u32{1} << (offset / 32);
    }

    [[nodiscard]] usize size() const
    {
        return count_;
    }

    void visit(auto visit_leaf) const
    {
        for (auto remaining = occupied_; remaining; remaining &= remaining - 1)
        {
            const usize word = lowest_bit(remaining);
            for (auto bits = words_[word]; bits; bits &= bits - 1)
            {
                visit_leaf(First + word * 32 + lowest_bit(bits));
            }
        }
    }
};
} // namespace ok::arch::execution

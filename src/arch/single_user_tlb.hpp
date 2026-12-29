#pragma once

#include "ok/arch/execution.hpp"

namespace ok::arch::detail
{
// One user translation context on an untranslated or separately tagged UP
// kernel. No other CPU walks these tables. Every edit, including eviction
// from another space's device cache, revokes the match before the next entry.
class SingleUserTlb
{
public:
    void changed() noexcept
    {
        cached_ = {};
    }

    void changed(execution::AddressSpace space) noexcept
    {
        if (matches(space))
        {
            changed();
        }
    }

    [[nodiscard]] bool select(execution::AddressSpace space) noexcept
    {
        const bool flush = !matches(space);
        cached_ = space;
        return flush;
    }

private:
    bool matches(execution::AddressSpace space) const noexcept
    {
        return cached_.root && cached_.root == space.root && cached_.slot == space.slot
               && cached_.generation == space.generation;
    }

    execution::AddressSpace cached_{};
};
} // namespace ok::arch::detail

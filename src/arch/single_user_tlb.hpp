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

    [[nodiscard]] bool select(execution::AddressSpace space) noexcept
    {
        const bool flush = !cached_.root || cached_.root != space.root || cached_.slot != space.slot
                           || cached_.generation != space.generation;
        cached_ = space;
        return flush;
    }

private:
    execution::AddressSpace cached_{};
};
} // namespace ok::arch::detail

#pragma once

#include <span>
#include <utility>

namespace ok::user::native
{
template <class Table>
auto scan_table(Table& table, bool empty)
{
    struct Range
    {
        decltype(table.begin()) first, last;

        bool empty() const
        {
            return !(first != last);
        }

        usize size() const
        {
            usize n = 0;
            for (auto it = first; it != last; ++it)
            {
                ++n;
            }
            return n;
        }

        auto begin() const
        {
            return first;
        }

        auto end() const
        {
            return last;
        }
    };

    return Range{empty ? table.end() : table.begin(), table.end()};
}

// Allocation precedes publication and retirement unlinks before destruction.
// A concurrent new owner still performs its own post-arm readiness check.
template <class Pool, class Table>
auto wait_scan(const Pool& pool, const Table& table)
{
    return scan_table(table, pool.empty());
}
} // namespace ok::user::native

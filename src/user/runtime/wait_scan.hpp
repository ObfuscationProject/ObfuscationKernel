#pragma once

#include <span>

namespace ok::user::native
{
// Allocation precedes publication and retirement unlinks before destruction.
// A concurrent new owner still performs its own post-arm readiness check.
template <class Pool, class Table>
auto wait_scan(const Pool& pool, const Table& table)
{
    return std::span{table.data(), pool.empty() ? 0 : table.size()};
}
} // namespace ok::user::native

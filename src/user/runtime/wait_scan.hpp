#pragma once

#include "ok/memory/kernel_entry_stack_pool.hpp"
#include "ok/smp/smp.hpp"

#include <span>
#include <utility>

namespace ok::user::native
{
// Keep the lease as the lookup key. Only published waits belong to a sweep.
template <class T>
class WaitTable : public memory::LeaseTable<T>
{
public:
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
    void mark(usize slot, bool active)
    {
        const smp::ScopedSpinLock hold(writers_);
        pending_.set_active(slot, active);
    }

    bool published(usize slot) const
    {
        return pending_.active(slot);
    }

    usize next(usize first) const
    {
        return pending_.next(first);
    }

    template <class Column>
    using Cursor = typename memory::LeaseTable<T>::template Cursor<Column>;

    auto begin()
    {
        return Cursor<WaitTable>{this, next(0)};
    }

    auto end()
    {
        return Cursor<WaitTable>{this, this->size()};
    }

    auto begin() const
    {
        return Cursor<const WaitTable>{this, next(0)};
    }

    auto end() const
    {
        return Cursor<const WaitTable>{this, this->size()};
    }

private:
    memory::RowBits<memory::KernelEntryStackPool::capacity> pending_{};
    smp::SpinLock writers_{};
#else
    // Flat hosted fixtures search for free entries without a lease.
    void mark(usize, bool)
    {
    }
#endif
};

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

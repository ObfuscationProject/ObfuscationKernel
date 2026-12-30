#pragma once

#include "ok/arch/execution.hpp"

namespace ok::arch::execution::x86_tables
{
// A space always needs these three zeroed pages. Keep the original
// independent allocation path when the identity window is fragmented.
template <typename Table>
struct RootTables
{
    Table* pml4{};
    Table* pdpt{};
    Table* directory{};
    bool contiguous{};

    Status acquire(auto single, uptr limit = user_begin)
    {
        static_assert(sizeof(Table) == page_size);
        if (auto run = allocate_table_pages(3))
        {
            const auto base = run.value();
            if (base < limit && 3 * page_size <= limit - base)
            {
                pml4 = reinterpret_cast<Table*>(base);
                pdpt = reinterpret_cast<Table*>(base + page_size);
                directory = reinterpret_cast<Table*>(base + 2 * page_size);
                contiguous = true;
                return {};
            }
            if (auto status = release_table_pages(base, 3); !status)
            {
                return status;
            }
        }
        else if (run.status().code() != StatusCode::no_memory)
        {
            return run.status();
        }
        for (auto** table : {&pml4, &pdpt, &directory})
        {
            auto allocated = single();
            if (!allocated)
            {
                // The caller retires every acquired table on failure.
                return allocated.status();
            }
            *table = allocated.value();
        }
        return {};
    }

    void release(Status& result, auto single)
    {
        if (contiguous)
        {
            if (auto status = release_table_pages(reinterpret_cast<uptr>(pml4), 3); !status && result)
            {
                result = status;
            }
            *this = {};
            return;
        }
        single(directory, result);
        single(pdpt, result);
        single(pml4, result);
    }
};
} // namespace ok::arch::execution::x86_tables

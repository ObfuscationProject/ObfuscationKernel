#pragma once

#include "ok/arch/direct.hpp"
#include "ok/arch/execution.hpp"

namespace ok::arch::execution::x86_tables
{
// Fall back to independent pages when direct memory is fragmented.
template <typename Table>
struct RootTables
{
    Table* pml4{};
    Table* pdpt{};
    Table* directories[2]{};

    bool contiguous{};

    u64& entry(usize index) const
    {
        return directories[index >> 9]->entries[index & 511];
    }

    Status acquire(auto single, uptr limit = ram_base + arch::x86::ram_size)
    {
        static_assert(sizeof(Table) == page_size);
        if (auto run = allocate_table_pages(4))
        {
            const auto base = run.value();
            if (base - ram_base < limit - ram_base && 4 * page_size <= limit - base)
            {
                pml4 = reinterpret_cast<Table*>(base);
                pdpt = reinterpret_cast<Table*>(base + page_size);
                directories[0] = reinterpret_cast<Table*>(base + 2 * page_size);
                directories[1] = reinterpret_cast<Table*>(base + 3 * page_size);
                contiguous = true;
                return {};
            }
            if (auto status = release_table_pages(base, 4); !status)
            {
                return status;
            }
        }
        else if (run.status().code() != StatusCode::no_memory)
        {
            return run.status();
        }
        for (auto** table : {&pml4, &pdpt, &directories[0], &directories[1]})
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
            if (auto status = release_table_pages(reinterpret_cast<uptr>(pml4), 4); !status && result)
            {
                result = status;
            }
            *this = {};
            return;
        }
        single(directories[1], result);
        single(directories[0], result);
        single(pdpt, result);
        single(pml4, result);
    }
};
} // namespace ok::arch::execution::x86_tables

// Address-space slot tables (ok/arch/execution_spaces.hpp) over a counting
// table-page mock: a growable table goes back with its last space, a fixed one
// stays until release_idle() (the shutdown retirement) and can be re-made.
#include "ok/arch/execution_spaces.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace
{
long live_pages = 0;
std::vector<void*> runs;
} // namespace

namespace ok::arch::execution
{
Result<uptr> allocate_table_pages(usize pages, usize)
{
    void* run = std::aligned_alloc(page_size, pages * page_size);
    if (!run)
    {
        return Status::no_memory("mock table pages");
    }
    live_pages += static_cast<long>(pages);
    return reinterpret_cast<uptr>(run);
}

Status release_table_pages(uptr address, usize pages)
{
    std::free(reinterpret_cast<void*>(address));
    live_pages -= static_cast<long>(pages);
    return Status::success();
}
} // namespace ok::arch::execution

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

struct Space
{
    ok::u64 marker{};
};

template <typename Table>
int exercise(bool fixed)
{
    static Table table;
    CHECK(table.release_idle());
    auto first = table.acquire();
    CHECK(first);
    first.value()->root = 0x1000;
    const auto generation = first.value()->generation;
    CHECK(live_pages > 0);
    CHECK(table.release_idle().code() == ok::StatusCode::busy);
    CHECK(table.release(first.value()->space));
    CHECK((live_pages > 0) == fixed);
    CHECK(table.release_idle());
    CHECK(live_pages == 0 && !table.capacity() && !table.pages());
    auto again = table.acquire();
    CHECK(again && again.value()->generation != generation && live_pages > 0);
    CHECK(table.release(again.value()->space) && table.release_idle() && live_pages == 0);
    return 0;
}

int main()
{
    if (exercise<ok::arch::execution::SpaceTable<Space>>(false))
    {
        return 1;
    }
    if (exercise<ok::arch::execution::SpaceTable<Space, ok::arch::execution::fixed_space_slots>>(true))
    {
        return 1;
    }
    std::printf(
        "PASS address-space slot tables: growable returns with its last space, fixed returns on release_idle\n"
    );
    return 0;
}

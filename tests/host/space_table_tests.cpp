// Address-space slot tables (ok/arch/execution_spaces.hpp) over a counting
// table-page mock: a growable table goes back with its last space, a fixed one
// stays until release_idle() (the shutdown retirement) and can be re-made. Then
// the in-place table update (update_tables) against a model of translation
// tables: random directory pairs must end as a fresh build would, touch only
// what differs, and never let an address reach two frames.
#include "ok/arch/execution_spaces.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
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

using ok::Status;
using ok::u8;
using ok::uptr;
using ok::usize;
using ok::arch::execution::MappingView;
using ok::arch::execution::page_size;
using ok::arch::execution::PageMapping;
using ok::arch::execution::user_begin;

// Leaves in tables of eight pages; a translation some CPU may still hold stays
// in `cached` until settle().
struct Tables
{
    std::map<uptr, PageMapping>& leaves;
    std::set<uptr>& tables;
    usize budget;
    std::map<uptr, uptr> cached{};
    usize writes{}, clears{}, settles{}, publishes{};
    bool broken{};

    Status prepare(const PageMapping& page, bool described)
    {
        if (page.flags == 0)
        {
            return {};
        }
        if (!tables.contains(page.virtual_address / (8 * page_size)))
        {
            if (!budget)
            {
                return Status::no_memory("model leaf table");
            }
            --budget;
            tables.insert(page.virtual_address / (8 * page_size));
        }
        return !described && leaves.contains(page.virtual_address) ? Status::already_exists("model leaf") : Status{};
    }

    void write(const PageMapping& page)
    {
        const auto live = leaves.find(page.virtual_address);
        const auto held = cached.find(page.virtual_address);
        broken |= page.flags == 0 || !tables.contains(page.virtual_address / (8 * page_size));
        broken |= live != leaves.end() && live->second.physical_address != page.physical_address;
        broken |= held != cached.end() && held->second != page.physical_address;
        leaves[page.virtual_address] = page;
        cached[page.virtual_address] = page.physical_address;
        ++writes;
    }

    void clear(uptr address)
    {
        const auto live = leaves.find(address);
        broken |= live == leaves.end();
        if (live != leaves.end())
        {
            cached[address] = live->second.physical_address;
            leaves.erase(live);
        }
        ++clears;
    }

    void settle()
    {
        cached.clear();
        ++settles;
    }

    void publish()
    {
        ++publishes;
    }
};

std::vector<PageMapping> directory(std::mt19937& random, const std::vector<PageMapping>* near)
{
    std::vector<PageMapping> result;
    // Often sparse, so that an update needs new leaf tables, and often only a
    // few pages differ.
    const usize pages = 1 + random() % 40, holes = 2 + random() % 3, stays = 2 + random() % 30;
    for (usize page = 0; page < 40; ++page)
    {
        const uptr address = user_begin + page * page_size;
        const PageMapping* old = nullptr;
        for (usize index = 0; near && index < near->size(); ++index)
        {
            old = (*near)[index].virtual_address == address ? &(*near)[index] : old;
        }
        if (near && random() % stays)
        {
            if (old)
            {
                result.push_back(*old); // Most of a directory stays.
            }
            continue;
        }
        if ((!near && page >= pages) || random() % holes == 0)
        {
            continue;
        }
        PageMapping mapping{address, (1 + random() % 6) * page_size, static_cast<u8>("\0\1\3\5"[random() % 4])};
        if (old && random() % 2)
        {
            mapping.physical_address = old->physical_address;
        }
        result.push_back(mapping);
    }
    return result;
}

bool described(const std::map<uptr, PageMapping>& leaves, const std::vector<PageMapping>& pages)
{
    usize accessible = 0;
    for (const auto& page : pages)
    {
        const auto leaf = leaves.find(page.virtual_address);
        accessible += page.flags != 0;
        if (page.flags
            && (leaf == leaves.end() || leaf->second.physical_address != page.physical_address
                || leaf->second.flags != page.flags))
        {
            return false;
        }
    }
    return accessible == leaves.size();
}

int updates()
{
    std::mt19937 random(20261223);
    usize refused = 0, moved = 0, kept = 0;
    for (unsigned round = 0; round < 20000; ++round)
    {
        const auto before = directory(random, nullptr);
        const auto after = directory(random, &before);
        std::map<uptr, PageMapping> leaves;
        std::set<uptr> tables;
        for (const auto& page : before)
        {
            if (page.flags)
            {
                leaves[page.virtual_address] = page;
                tables.insert(page.virtual_address / (8 * page_size));
            }
        }
        usize changed = 0, touched = 0;
        CHECK(
            ok::arch::execution::for_each_change(
                MappingView{before},
                MappingView{after},
                [&](const PageMapping* old, const PageMapping* next)
                {
                    const bool was = old && old->flags, is = next && next->flags;
                    touched += was || is;
                    changed += was && is && old->physical_address != next->physical_address;
                    return Status{};
                }
            )
        );
        Tables model{leaves, tables, random() % 8 ? usize{40} : random() % 3};
        const auto status = ok::arch::execution::update_tables(MappingView{before}, MappingView{after}, model);
        CHECK(!model.broken);
        if (after.empty())
        {
            CHECK(!status && described(leaves, before));
            continue;
        }
        if (!status)
        {
            CHECK(status.code() == ok::StatusCode::no_memory && !model.writes && !model.clears);
            CHECK(described(leaves, before));
            ++refused;
            continue;
        }
        CHECK(described(leaves, after));
        CHECK(model.writes + model.clears == touched + changed); // A moved page is cleared, then written.
        CHECK(model.settles <= 1 && model.publishes <= 1 && (touched || (!model.settles && !model.publishes)));
        CHECK(!model.clears || model.settles == 1);
        moved += changed;
        kept += model.settles == 0;
    }
    CHECK(refused > 200 && moved > 1000 && kept > 200);
    // A translation that no record describes (a driver-backed page) refuses.
    const std::vector<PageMapping> one{{user_begin, page_size, 3}};
    const std::vector<PageMapping> two{{user_begin, page_size, 3}, {user_begin + page_size, 2 * page_size, 3}};
    std::map<uptr, PageMapping> leaves{{user_begin, one[0]}, {user_begin + page_size, two[1]}};
    std::set<uptr> tables{user_begin / (8 * page_size)};
    Tables model{leaves, tables, 1};
    CHECK(
        ok::arch::execution::update_tables(MappingView{one}, MappingView{two}, model).code()
        == ok::StatusCode::already_exists
    );
    CHECK(!model.writes && !model.clears && leaves.size() == 2);
    // A directory out of order is refused wherever the disorder is: inside
    // the change or where it meets the records both directories share.
    const auto at = [](uptr page) { return PageMapping{user_begin + page * page_size, (page + 1) * page_size, 3}; };
    const std::vector<PageMapping> good{at(0), at(4), at(9)};
    const std::vector<std::vector<PageMapping>> wrong{
        {at(0), at(4), at(3), at(9)},
        {at(0), at(4), at(4), at(9)},
        {at(0), at(4), at(12), at(9)},
        {at(0), at(6), at(5), at(4), at(9)},
        {at(4), at(0), at(9)},
        {at(0), at(4), at(9), at(8)}
    };
    for (const auto& next : wrong)
    {
        CHECK(
            ok::arch::execution::update_tables(MappingView{good}, MappingView{next}, model).code()
            == ok::StatusCode::invalid_argument
        );
        CHECK(!model.writes && !model.clears);
    }
    std::printf(
        "PASS in-place table updates: 20000 directory pairs, refused=%zu moved=%zu kept=%zu\n",
        refused,
        moved,
        kept
    );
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
    if (updates())
    {
        return 1;
    }
    std::printf(
        "PASS address-space slot tables: growable returns with its last space, fixed returns on release_idle\n"
    );
    return 0;
}

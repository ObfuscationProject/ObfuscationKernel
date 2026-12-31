// Address-space slot tables (ok/arch/execution_spaces.hpp) over a counting
// table-page mock: a growable table goes back with its last space, a fixed one
// stays until release_idle() (the shutdown retirement) and can be re-made. Then
// the in-place table update (update_tables) against a model of translation
// tables: random directory pairs must end as a fresh build would, touch only
// what differs, and never let an address reach two frames.
#include "../../src/arch/installed_leaves.hpp"
#include "../../src/arch/x86_64/root_tables.hpp"
static unsigned table_visits;
#define OK_TABLE_VISIT() ++table_visits
#include "ok/arch/execution_spaces.hpp"
#undef OK_TABLE_VISIT

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <utility>
#include <vector>

namespace
{
long live_pages = 0;
bool refuse{}, fragmented{};
unsigned acquired{}, released{};

} // namespace

namespace ok::arch::execution
{
Result<uptr> allocate_table_pages(usize pages, usize)
{
    if (refuse || (fragmented && pages > 1))
    {
        return Status::no_memory("mock refusal");
    }
    void* run = std::aligned_alloc(page_size, pages * page_size);
    if (!run)
    {
        return Status::no_memory("mock table pages");
    }
    std::memset(run, 0, pages * page_size);
    ++acquired;
    live_pages += static_cast<long>(pages);
    return reinterpret_cast<uptr>(run);
}

Status release_table_pages(uptr address, usize pages)
{
    std::free(reinterpret_cast<void*>(address));
    ++released;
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
using ok::arch::execution::layout_base;
using ok::arch::execution::MappingView;
using ok::arch::execution::page_size;
using ok::arch::execution::PageMapping;
using ok::arch::execution::user_begin;

namespace hw = ok::arch::execution;

int stable_chunks()
{
    hw::SpaceTable<Space, 2065> table;
    auto first = table.acquire();
    CHECK(first && table.pages() == 1 && table.capacity() < 2065);
    auto* anchor = first.value();
    table.publish(*anchor, 1);
    const auto handle = table.handle(*anchor);
    while (table.live() < table.capacity())
    {
        CHECK(table.acquire());
    }
    refuse = true;
    CHECK(!table.acquire() && table.find(handle) == &anchor->space);
    refuse = false;
    while (table.live() < 2065)
    {
        CHECK(table.acquire());
    }
    CHECK(!table.acquire() && table.find(handle) == &anchor->space);
    CHECK(table.release(anchor->space));
    CHECK(table.acquire().value() == anchor && !table.find(handle));
    usize count{};
    table.each(
        [&](Space& space, uptr)
        {
            if (table.release(space))
            {
                ++count;
            }
        }
    );
    CHECK(count == 2065 && table.release_idle() && !live_pages);
    return 0;
}

int device_keys()
{
    hw::SpaceTable<Space> table;
    hw::DevicePageCache<2> cache;
    auto first = table.acquire();
    auto second = table.acquire();
    CHECK(first && second);
    // Model the generation sequence wrapping while the first slot stays live.
    second.value()->generation = first.value()->generation;
    const auto a = table.slot_key(*first.value()), b = table.slot_key(*second.value());
    CHECK(a && b && a != b);
    table.publish(*first.value(), a);
    table.publish(*second.value(), b);
    const auto original = table.handle(*first.value());
    const auto other = table.handle(*second.value());
    cache.insert(a, {user_begin, page_size});
    cache.insert(b, {user_begin, 2 * page_size});
    CHECK(cache.find(a, user_begin)->physical_address == page_size);
    CHECK(cache.clear(a, 0, 0, [](const auto&) {}) == 1);
    CHECK(cache.find(b, user_begin)->physical_address == 2 * page_size);
    CHECK(table.release(first.value()->space));
    auto reused = table.acquire();
    CHECK(reused && table.slot_key(*reused.value()) == a && !cache.find(a, user_begin));
    table.publish(*reused.value(), a);
    CHECK(!table.find(original) && table.find(other));
    CHECK(table.release(reused.value()->space));
    // Growth moves every entry but keeps its slot and the cached page.
    const auto capacity = table.capacity();
    std::vector<hw::AddressSpace> extra;
    while (table.capacity() == capacity)
    {
        auto entry = table.acquire();
        CHECK(entry);
        table.publish(*entry.value(), table.slot_key(*entry.value()));
        extra.push_back(table.handle(*entry.value()));
    }
    CHECK(table.find(other) && cache.find(other.root, user_begin)->physical_address == 2 * page_size);
    for (const auto& handle : extra)
    {
        CHECK(table.release(*table.find(handle)));
    }
    CHECK(cache.clear(b, 0, 0, [](const auto&) {}) == 1);
    CHECK(table.release(*table.find(other)) && !live_pages);
    return 0;
}

// A model of the cache with random work, then a whole picture walked by columns.
int device_page_cache()
{
    constexpr usize entries = 61;
    hw::DevicePageCache<entries> cache;
    std::map<std::pair<uptr, uptr>, uptr> model;
    ok::u32 state = 7;
    const auto next = [&](ok::u32 limit)
    {
        state = state * 1103515245u + 12345u;
        return (state >> 16) % limit;
    };
    usize evicted = 0;
    for (ok::u32 step = 1; step < 40000; ++step)
    {
        // Slot keys are small, root tables are page addresses.
        const uptr key = next(2) ? next(4) + 1 : (next(4) + 1) * page_size;
        const uptr page = user_begin + next(40) * page_size;
        if (next(4))
        {
            const bool known = model.contains({key, page});
            const auto displaced = cache.insert(key, {page, step * page_size});
            CHECK(!displaced.key || (!known && model.size() == entries));
            if (displaced.key)
            {
                CHECK(model.erase({displaced.key, displaced.page.virtual_address}) == 1);
                ++evicted;
            }
            model[{key, page}] = step * page_size;
        }
        else
        {
            const usize pages = next(3) ? next(90) : 0;
            usize seen = 0;
            const auto cleared = cache.clear(
                key,
                page,
                pages,
                [&](const auto& entry)
                {
                    const uptr at = entry.page.virtual_address;
                    seen += entry.key == key && (!pages || (at >= page && at < page + pages * page_size))
                            && model.erase({key, at});
                }
            );
            CHECK(cleared == seen);
            for (const auto& [name, physical] : model)
            {
                CHECK(name.first != key || (pages && (name.second < page || name.second >= page + pages * page_size)));
            }
        }
        CHECK(cache.live() == model.size() && cache.evictions() == evicted);
        const auto* found = cache.find(key, page + 5);
        const auto expected = model.find({key, page});
        CHECK(
            (found != nullptr) == (expected != model.end()) && (!found || found->physical_address == expected->second)
        );
    }
    CHECK(evicted > 100);

    // Two processes show two 1024x768 pictures each: every page stays.
    static hw::DevicePageCache<hw::device_page_cache_entries> desktop;
    usize faults = 0;
    for (usize column = 0; column < 4; ++column)
    {
        for (uptr key : {uptr{1}, uptr{2}})
        {
            for (uptr page = user_begin; page < user_begin + 2 * 768 * page_size; page += page_size)
            {
                if (!desktop.find(key, page))
                {
                    ++faults;
                    desktop.insert(key, {page, page});
                }
            }
        }
    }
    CHECK(faults == 4 * 768 && !desktop.evictions());
    return 0;
}

struct LeafTable
{
    uptr entries[page_size / sizeof(uptr)];
};

// Leaves in tables of eight pages; a translation some CPU may still hold stays
// in `cached` until settle().
struct Tables
{
    std::map<uptr, PageMapping>& leaves;
    std::set<uptr>& tables;
    usize budget;
    hw::StagedTables<LeafTable> staged{};
    std::vector<LeafTable*> installed{};
    std::map<uptr, PageMapping> cached{};
    usize prepares{}, writes{}, clears{}, settles{}, publishes{}, settles_at_write{};
    bool broken{};

    ~Tables()
    {
        for (auto* table : installed)
        {
            hw::release_table_pages(reinterpret_cast<uptr>(table), 1);
        }
    }

    void install(usize index, LeafTable* table)
    {
        broken |= !tables.insert(index).second;
        for (auto entry : table->entries)
        {
            broken |= entry != 0;
        }
        installed.push_back(table);
    }

    Status prepare(const PageMapping& page, bool described)
    {
        ++prepares;
        if (page.flags == 0)
        {
            return {};
        }
        const auto index = page.virtual_address / (8 * page_size);
        if (!tables.contains(index))
        {
            return staged.stage(
                index,
                [&]() -> ok::Result<LeafTable*>
                {
                    if (static_cast<usize>(live_pages) >= budget)
                    {
                        return Status::no_memory("model leaf table");
                    }
                    auto run = hw::allocate_table_pages(1);
                    if (!run)
                    {
                        return run.status();
                    }
                    return reinterpret_cast<LeafTable*>(run.value());
                }
            );
        }
        return !described && leaves.contains(page.virtual_address) ? Status::already_exists("model leaf") : Status{};
    }

    void write(const PageMapping& page)
    {
        const auto live = leaves.find(page.virtual_address);
        const auto held = cached.find(page.virtual_address);
        broken |= page.flags == 0 || !tables.contains(page.virtual_address / (8 * page_size));
        broken |= live != leaves.end() && live->second.physical_address != page.physical_address;
        if (held != cached.end())
        {
            broken |= held->second.physical_address != page.physical_address;
            broken |= (held->second.flags & hw::page_write) && (page.flags & hw::page_execute);
            broken |= (held->second.flags & hw::page_execute) && (page.flags & hw::page_write);
        }
        leaves[page.virtual_address] = page;
        cached[page.virtual_address] = page;
        settles_at_write = settles;
        ++writes;
    }

    void clear(uptr address)
    {
        const auto live = leaves.find(address);
        broken |= live == leaves.end();
        if (live != leaves.end())
        {
            cached[address] = live->second;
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
                    changed += was && is
                               && (old->physical_address != next->physical_address
                                   || (old->flags == 3 && next->flags == 5) || (old->flags == 5 && next->flags == 3));
                    return Status{};
                }
            )
        );
        Tables model{leaves, tables, random() % 8 ? usize{40} : random() % 3};
        model.cached = leaves;
        const auto original = tables;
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
            CHECK(tables == original && !live_pages && !model.settles && !model.publishes);
            ++refused;
            continue;
        }
        CHECK(described(leaves, after));
        CHECK(model.writes + model.clears == touched + changed); // Includes W^X switches.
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

int publication()
{
    constexpr u8 read = hw::page_read, write = read | hw::page_write, code = read | hw::page_execute;
    for (const u8 old : {u8{0}, read, write, code})
    {
        const PageMapping before[]{{user_begin, page_size, old}};
        const PageMapping after[]{{user_begin, page_size, old == code ? write : code}};
        std::map<uptr, PageMapping> leaves;
        std::set<uptr> tables;
        if (old)
        {
            leaves[user_begin] = before[0];
            tables.insert(user_begin / (8 * page_size));
        }
        Tables model{leaves, tables, 1};
        model.cached = leaves;
        CHECK(hw::update_tables<true>(before, after, model));
        CHECK(!model.broken && model.clears == (old != 0));
        CHECK(model.settles_at_write == (old == write ? 2u : 1u));
        CHECK(model.writes == 1 && model.publishes == 1);
    }
    // A hart already running in the space must leave before fresh code appears.
    const PageMapping before[]{{user_begin, page_size, read}};
    PageMapping after[]{before[0], {user_begin + 8 * page_size, 2 * page_size, code}};
    for (const u8 flags : {code, write})
    {
        after[1].flags = flags;
        std::map<uptr, PageMapping> leaves{{user_begin, before[0]}};
        std::set<uptr> tables{user_begin / (8 * page_size)};
        Tables model{leaves, tables, 1};
        CHECK(hw::update_tables<true>(before, after, model));
        CHECK(!model.broken && !model.clears && model.writes == 1 && model.publishes == 1);
        CHECK(model.settles == (flags == code) && model.settles_at_write == model.settles);
    }
    return 0;
}

// Count work on the two new pages independently of guest timing.
int data_addition()
{
    std::vector<PageMapping> pages;
    std::map<uptr, PageMapping> leaves;
    std::set<uptr> tables;
    for (usize i = 0; i < 5122; ++i)
    {
        pages.push_back({user_begin + i * page_size, (i + 1) * page_size, 3});
        if (i < 5120)
        {
            leaves[pages.back().virtual_address] = pages.back();
            tables.insert(pages.back().virtual_address / (8 * page_size));
        }
    }
    Tables model{leaves, tables, 1};
    CHECK(hw::update_tables<true>({pages.data(), 5120}, MappingView{pages}, model));
    CHECK(!model.broken && model.prepares == 2 && model.writes == 2 && model.publishes == 1);
    CHECK(!model.settles && !model.clears && model.installed.size() == 1);
    return 0;
}

int refusal()
{
    const PageMapping before[]{{user_begin, page_size, 3}};
    const PageMapping after[]{
        before[0],
        {user_begin + 8 * page_size, 2 * page_size, 3},
        {user_begin + 9 * page_size, 3 * page_size, 3},
        {user_begin + 16 * page_size, 4 * page_size, 3}
    };
    for (const bool conflict : {false, true})
    {
        std::map<uptr, PageMapping> leaves{{user_begin, before[0]}};
        std::set<uptr> tables{user_begin / (8 * page_size)};
        if (conflict)
        {
            leaves[after[3].virtual_address] = after[3];
            tables.insert(after[3].virtual_address / (8 * page_size));
        }
        const auto original = tables;
        Tables model{leaves, tables, 1};
        const auto status = hw::update_tables(before, after, model);
        CHECK(status.code() == (conflict ? ok::StatusCode::already_exists : ok::StatusCode::no_memory));
        CHECK(!live_pages && tables == original && !model.writes && !model.clears && !model.settles);
        CHECK(model.installed.empty() && leaves.size() == original.size());
        if (!conflict)
        {
            model.budget = 2;
            CHECK(hw::update_tables(before, after, model));
            CHECK(!model.broken && live_pages == 2 && tables.size() == 3 && leaves.size() == 4);
        }
    }
    return 0;
}

// Empty leaves still belong to the space after unmap. The release walk
// must visit each installed page once, including a partially built directory.
template <ok::usize First, ok::usize Count>
int sparse_leaves()
{
    ok::arch::execution::InstalledLeaves<First, Count> installed;
    std::set<ok::usize> expected;
    auto matches = [&]
    {
        std::vector<ok::usize> visits;
        installed.visit([&](auto index) { visits.push_back(index); });
        return visits.size() == installed.size() && visits == std::vector(expected.begin(), expected.end());
    };
    CHECK(matches());
    for (const auto index : {First + Count - 1, First, First + 31, First + 32, First + 31})
    {
        installed.add(index);
        expected.insert(index);
        CHECK(matches());
    }
    for (auto index = First; index < First + Count; ++index)
    {
        installed.add(index);
        expected.insert(index);
    }
    CHECK(matches());
    installed = {};
    expected.clear();
    CHECK(matches());
    return 0;
}

int patch_update()
{
    std::array<PageMapping, 2048> pages;
    std::array<PageMapping, 16> saved;
    std::map<uptr, PageMapping> leaves;
    std::set<uptr> tables;
    for (usize i = 0; i < pages.size(); ++i)
    {
        pages[i] = {user_begin + i * page_size, (i + 1) * page_size, 3};
    }
    constexpr usize first = 1024;
    for (usize i = 0; i < saved.size(); ++i)
    {
        auto& page = pages[first + i];
        saved[i] = leaves[page.virtual_address] = page;
        tables.insert(page.virtual_address / (8 * page_size));
        page.flags = 1;
    }
    hw::MappingChange change{saved.data(), first, saved.size(), saved.size()};
    MappingView before{pages}, after{pages};
    before.change = &change;
    Tables model{leaves, tables, 0};
    table_visits = 0;
    CHECK(hw::update_tables(before, after, model));
    CHECK(table_visits == 32 && !model.publishes);
    CHECK(!model.broken && model.prepares == 16 && model.writes == 16 && model.settles == 1);
    // Both directions keep the leaves and still drain once per edit.
    {
        Tables pair{leaves, tables, 0};
        table_visits = 0;
        for (const auto flags : {3, 1})
        {
            for (usize i = 0; i < saved.size(); ++i)
            {
                saved[i] = pages[first + i];
                pages[first + i].flags = flags;
            }
            CHECK((hw::update_tables<false, false>(before, pages, pair)));
            for (usize i = 0; i < saved.size(); ++i)
            {
                CHECK(leaves.at(pages[first + i].virtual_address).flags == flags);
            }
        }
        CHECK(table_visits == 64 && !pair.prepares && !pair.clears && !pair.publishes);
        CHECK(!pair.broken && pair.writes == 32 && pair.settles == 2);
    }
    // A COW sibling stays read-only. Repeating that edit needs no drain.
    {
        Tables rights{leaves, tables, 0};
        std::copy_n(pages.data() + first, saved.size(), saved.data());
        for (usize i = 1; i < saved.size(); ++i)
        {
            pages[first + i].flags = 3;
        }
        pages[first].copy_on_write = 1;
        table_visits = 0;
        CHECK((hw::update_tables<false, false>(before, pages, rights)));
        CHECK(table_visits == 32 && !rights.prepares && rights.writes == 15 && rights.settles == 1 && !rights.broken);
        CHECK(leaves.at(pages[first].virtual_address).flags == 1);
        std::copy_n(pages.data() + first, saved.size(), saved.data());
        CHECK((hw::update_tables<false, false>(before, pages, rights)));
        CHECK(rights.writes == 15 && rights.settles == 1);
        // The last page needs a new table. Failure must precede all stores.
        const auto last = first + saved.size() - 1;
        pages[first + 1].flags = 1;
        const auto index = pages[last].virtual_address / (8 * page_size);
        tables.erase(index);
        pages[last].flags = hw::page_read | hw::page_execute;
        CHECK((!hw::update_tables<false, false>(before, pages, rights)));
        CHECK(rights.prepares && rights.writes == 15 && rights.settles == 1);
        tables.insert(index);
        pages[last] = saved.back();
        pages[first + 1] = saved[1];
    }
    change.inserted = 15;
    CHECK(!hw::narrow_change(before, after));
    change.inserted = 16;
    CHECK(hw::narrow_change(before, after));
    CHECK(before.records == saved.data() && before.size() == 16 && after.size() == 16);
    // Remove, admit cold reservations, then populate the same slice.
    for (usize i = 0; i < saved.size(); ++i)
    {
        saved[i] = pages[first + i];
    }
    std::move(pages.begin() + first + saved.size(), pages.end(), pages.begin() + first);
    change.inserted = 0;
    before = pages;
    before.change = &change;
    table_visits = 0;
    CHECK(hw::update_tables(before, {pages.data(), pages.size() - saved.size()}, model));
    CHECK(table_visits == 16 && model.clears == 16 && model.settles == 2 && !model.publishes);
    std::move_backward(pages.begin() + first, pages.end() - saved.size(), pages.end());
    for (usize i = 0; i < saved.size(); ++i)
    {
        pages[first + i] = {saved[i].virtual_address, 0, 0};
        pages[first + i].deferred = PageMapping::demand_zero | hw::page_read;
    }
    change = {nullptr, first, 0, saved.size()};
    before.count -= saved.size();
    table_visits = 0;
    CHECK(hw::update_tables(before, pages, model));
    CHECK(table_visits == 16 && model.settles == 2 && !model.publishes);
    std::array<PageMapping, 16> cold;
    for (usize i = 0; i < cold.size(); ++i)
    {
        cold[i] = pages[first + i];
        pages[first + i] = saved[i];
    }
    change = {cold.data(), first, cold.size(), saved.size()};
    before.count = pages.size();
    table_visits = 0;
    CHECK((hw::update_tables<false, false>(before, pages, model)));
    CHECK(table_visits == 32 && model.writes == 32 && model.settles == 2 && !model.publishes && !model.broken);
    return 0;
}

int fresh_directory()
{
    std::array<PageMapping, 18> pages;
    for (usize i = 0; i < pages.size(); ++i)
    {
        pages[i] = {layout_base + (496 + i) * page_size, (i + 1) * page_size, 3};
    }
    pages[16] = {pages[16].virtual_address, 0, 0};
    pages[16].deferred = PageMapping::demand_zero | hw::page_read;
    pages[17].flags = 0;
    usize checks{}, walked{}, encoded{};
    const auto allowed = [&](const auto& page)
    {
        ++checks;
        return page.flags != 7;
    };
    CHECK(hw::admit_mappings(pages, allowed) && checks == pages.size());
    pages[17].flags = 7;
    CHECK(!hw::admit_mappings(pages, allowed));
    pages[17].flags = 0;
    pages[17].virtual_address -= page_size;
    CHECK(!hw::admit_mappings(pages, allowed));
    pages[17].virtual_address += page_size;
    CHECK(!hw::admit_mappings({}, allowed));
    std::array<std::array<ok::u64, 512>, 2> tables{};
    const auto open = [&](usize i) -> ok::Result<ok::u64*>
    {
        if (i != walked++ || i >= tables.size())
        {
            return Status::fault("repeated table walk");
        }
        return tables[i].data();
    };
    CHECK(
        hw::build_leaves(
            pages,
            open,
            [&](const auto& page)
            {
                ++encoded;
                return page.physical_address;
            }
        )
    );
    CHECK(walked == 2 && encoded == 16 && !tables[1][0] && !tables[1][1]);
    CHECK(tables[0][496] == page_size && tables[0][511] == 16 * page_size);
    CHECK(!hw::build_leaves(pages, open, [](const auto&) { return 0; }));
    return 0;
}

int leaf_walks()
{
    hw::LeafCursor<uptr, 512> cursor;
    std::array<uptr, 512> words{};
    unsigned walks{};
    bool live{};
    auto leaf = [&](usize page)
    {
        return cursor.get(
            page * page_size,
            [&](uptr base)
            {
                ++walks;
                return live && base == 512 * page_size ? words.data() : nullptr;
            }
        );
    };
    CHECK(!leaf(512) && !leaf(513) && walks == 1);
    cursor.installed();
    live = true;
    for (usize pass = 0; pass < 2; ++pass)
    {
        for (usize i = 0; i < 16; ++i)
        {
            CHECK(leaf(512 + i) == &words[i]);
        }
    }
    CHECK(walks == 2 && leaf(1023) == &words[511]);
    CHECK(!leaf(1024) && walks == 3);
    return 0;
}

// A weakly ordered CPU: plain stores wait in a buffer that only a release
// drains, and a sibling walks to a new leaf in the moment it is stored.
int leaf_publication()
{
    struct Machine
    {
        ok::u64 frame{0xdead}; // What the frame's last owner left.
        std::optional<ok::u64> buffered{};
        ok::u64 seen{};
    } machine;

    struct Word
    {
        Machine& cpu;

        void store(ok::u64 leaf, std::memory_order order) const
        {
            if (order == std::memory_order_release && cpu.buffered)
            {
                cpu.frame = *std::exchange(cpu.buffered, {});
            }
            cpu.seen = leaf ? cpu.frame : 0;
        }
    };

    machine.buffered = 0; // clear_pages
    ok::arch::execution::publish_leaf(Word{machine}, ok::u64{0x1003});
    CHECK(machine.seen == 0 && !machine.buffered);
    return 0;
}

int roots()
{
    using namespace ok;
    using namespace ok::arch::execution;
    using Page = std::array<std::byte, page_size>;
    ok::arch::execution::x86_tables::RootTables<Page> root;
    unsigned singles{};
    auto get = [&]() -> Result<Page*>
    {
        if (++singles == 3)
        {
            return Status::no_memory("partial failure");
        }
        return reinterpret_cast<Page*>(allocate_table_pages(1).value());
    };
    auto put = [](Page*& page, Status& status)
    {
        if (page)
        {
            status = release_table_pages(reinterpret_cast<uptr>(page), 1);
            page = nullptr;
        }
    };
    Status result{};
    CHECK(root.acquire(get, ~uptr{}) && root.contiguous && live_pages == 4 && acquired == 1 && !singles);
    CHECK(reinterpret_cast<uptr>(root.pdpt) == reinterpret_cast<uptr>(root.pml4) + page_size);
    CHECK(reinterpret_cast<uptr>(root.directories[0]) == reinterpret_cast<uptr>(root.pdpt) + page_size);
    root.release(result, put);
    CHECK(result && !live_pages && released == 1 && !root.pml4);
    // Return an out-of-window run before trying the independent pages.
    CHECK(!root.acquire(get, 1) && !root.contiguous && live_pages == 2 && released == 2);
    root.release(result, put);
    CHECK(result && !live_pages && released == 4);
    fragmented = true;
    const auto previous = acquired;
    CHECK(root.acquire(get) && !root.contiguous && live_pages == 4 && acquired == previous + 4);
    root.release(result, put);
    CHECK(result && !live_pages && released == 8);
    fragmented = false;
    return 0;
}

int main()
{
    CHECK(!leaf_publication());
    CHECK(!roots());
    CHECK(!fresh_directory());
    CHECK(!leaf_walks());
    CHECK(!patch_update());
    CHECK((!sparse_leaves<0, 512>() && !sparse_leaves<256, 256>() && !sparse_leaves<64, 192>()));
    if (stable_chunks())
    {
        return 1;
    }
    if (exercise<ok::arch::execution::SpaceTable<Space>>(false))
    {
        return 1;
    }
    if (exercise<ok::arch::execution::SpaceTable<Space, ok::arch::execution::fixed_space_slots>>(true))
    {
        return 1;
    }
    if (device_keys() || device_page_cache() || publication() || data_addition() || refusal() || updates()
        || live_pages)
    {
        return 1;
    }
    std::printf(
        "PASS address-space slot tables: growable returns with its last space, fixed returns on release_idle\n"
    );
    return 0;
}

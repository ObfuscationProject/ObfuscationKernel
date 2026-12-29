// Driver-backed user mappings (ok/user/module_mappings.hpp, GPU plan K2 row
// 15; docs/modules/module-files.md) with a recording page-table backend:
// faults in two processes, a zap that clears both, a fault racing a zap
// (stale commit, then a retry), munmap trimming and splitting areas, fork,
// exit and exec calling map_close once per area, mprotect, file references
// balancing. A second build (OK_HOSTED_LOCK_MODEL, OK_LOCK_DEBUG) races host
// threads faulting, zapping and unmapping over one object. scope=model: no
// page table, CPU or module image.

#include "ok/arch/execution_spaces.hpp"
static thread_local unsigned chunk_visits;
#define OK_MODULE_CHUNK_VISIT() ++chunk_visits
#include "ok/user/module_mappings.hpp"
#undef OK_MODULE_CHUNK_VISIT

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <utility>

#include <sys/mman.h>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"

#include <chrono>
#endif

using namespace ok;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
constexpr uptr page = arch::execution::page_size;

// Each owner's installed translations, the roots it was asked to quiesce and
// every file reference (the module file table's count).
struct Recording
{
    std::mutex lock;
    std::map<std::pair<const void*, uptr>, uptr> installed;
    std::map<const void*, usize> quiesced;
    std::atomic<i64> references{0};
    std::atomic<usize> clears{0};
};

Recording recording;

struct RecordingBackend
{
    usize pages_in_use{};
    bool fail_growth{};
    std::function<void()> on_quiesce{};

    void* allocate_page()
    {
        if (fail_growth)
        {
            return nullptr;
        }
        ++pages_in_use;
        return ::operator new(arch::execution::page_size);
    }

    void release_page(void* page)
    {
        --pages_in_use;
        ::operator delete(page);
    }

    uptr clear(const void* owner, uptr address, usize pages)
    {
        const std::lock_guard guard(recording.lock);
        for (usize index = 0; index < pages; ++index)
        {
            recording.clears += recording.installed.erase({owner, address + index * page});
        }
        return reinterpret_cast<uptr>(owner);
    }

    Status insert(const void* owner, const arch::execution::PageMapping& mapping)
    {
        const std::lock_guard guard(recording.lock);
        auto [where, added] =
            recording.installed.try_emplace({owner, mapping.virtual_address}, mapping.physical_address);
        static_cast<void>(where);
        return added ? Status::success() : Status::already_exists("installed");
    }

    void quiesce(uptr root)
    {
        if (on_quiesce)
        {
            std::exchange(on_quiesce, {})();
        }
        const std::lock_guard guard(recording.lock);
        ++recording.quiesced[reinterpret_cast<const void*>(root)];
    }

    Status reference(ModuleFile*)
    {
        recording.references.fetch_add(1);
        return Status::success();
    }

    Status put(ModuleFile*)
    {
        CHECK(recording.references.fetch_sub(1) > 0);
        return Status::success();
    }
};

static_assert(user::ModuleMappingBackend<RecordingBackend>);
using Table = user::ModuleMappingTable<RecordingBackend>;

struct Buffer final : ModuleFileOperations
{
    std::atomic<usize> opens{0}, closes{0}, faults{0};
    uptr frames[4]{0x100000, 0x101000, 0x102000, 0x103000};

    void release(ModuleFile&) override
    {
    }

    i64 fault(ModuleFile&, void*, u64 index, ModuleFault& answer) override
    {
        faults.fetch_add(1);
        if (index >= 4)
        {
            return -14;
        }
        answer.frame.address = frames[index];
        answer.attribute = memory::MappingAttribute::write_combining;
        return 0;
    }

    void map_open(ModuleFile&, void*) override
    {
        opens.fetch_add(1);
    }

    void map_close(ModuleFile&, void*) override
    {
        closes.fetch_add(1);
    }
};

int parent_owner, child_owner, other_owner;
const void* const parent = &parent_owner;
const void* const child = &child_owner;
const void* const other = &other_owner;

bool installed(const void* owner, uptr address, uptr* frame = nullptr)
{
    const std::lock_guard guard(recording.lock);
    const auto found = recording.installed.find({owner, address});
    if (found == recording.installed.end())
    {
        return false;
    }
    if (frame)
    {
        *frame = found->second;
    }
    return true;
}

// The runtime's fault protocol against the table: prepare, ask the module
// with no lock, commit, finish; a stale commit asks again.
user::ModuleCommit fault(
    Table& table,
    const void* owner,
    uptr address,
    int* retries = nullptr,
    void (*between)(Table&) = nullptr
)
{
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        auto ticket = table.prepare(owner, address);
        if (!ticket)
        {
            return user::ModuleCommit::failed;
        }
        ModuleFault answer{};
        const auto result = ticket->file->operations->fault(*ticket->file, ticket->object, ticket->page, answer);
        if (between && attempt == 0)
        {
            between(table);
        }
        user::ModuleCommit committed = user::ModuleCommit::failed;
        if (result == 0)
        {
            committed = table.commit(*ticket, {0, answer.frame.address, 0, 0, static_cast<u8>(answer.attribute)});
        }
        CHECK(table.finish(*ticket));
        if (committed != user::ModuleCommit::stale)
        {
            return committed;
        }
        if (retries)
        {
            ++*retries;
        }
    }
    return user::ModuleCommit::stale;
}

void mappings()
{
    static Table table;
    static Buffer buffer;
    static ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    int object = 0;
    const uptr base = 0x50000000;
    const auto take = [&] { CHECK(table.backend().reference(&file)); };

    chunk_visits = 0;
    CHECK(table.past(parent, base, page) == base);
    CHECK(table.admit_protection(parent, base, base + page, 1).value() == 0);
    CHECK(!table.occupied(parent, base, base + page) && !chunk_visits);
    // One area of four object pages in the parent; refusals.
    take();
    auto area = table.add(parent, base, 4, &file, &object, 0, arch::execution::page_read | arch::execution::page_write);
    CHECK(area);
    CHECK(table.add(parent, base + page, 1, &file, &object, 0, 1).status().code() == StatusCode::already_exists);
    CHECK(table.add(parent, base + 1, 1, &file, &object, 0, 1).status().code() == StatusCode::invalid_argument);
    CHECK(table.occupied(parent, base + 3 * page, base + 9 * page) == base + 4 * page);
    CHECK(!table.occupied(child, base, base + page));
    CHECK(chunk_visits >= user::module_mapping_pages);
    CHECK(!table.prepare(parent, base + 4 * page));

    // Faults install the module's frames with the area's access.
    uptr frame{};
    CHECK(fault(table, parent, base + 2 * page + 17) == user::ModuleCommit::installed);
    CHECK(installed(parent, base + 2 * page, &frame) && frame == buffer.frames[2]);
    CHECK(fault(table, parent, base) == user::ModuleCommit::installed);
    // A second fault on an installed page (another thread won) is fine.
    CHECK(fault(table, parent, base) == user::ModuleCommit::installed);

    // fork: the child gets a copy (map_open), no translation, then faults.
    CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                      { return table.copy(parent, child, pending, cursor); }));
    CHECK(buffer.opens == 1 && table.areas_of(child) == 1);
    CHECK(!installed(child, base));
    CHECK(fault(table, child, base) == user::ModuleCommit::installed);
    CHECK(fault(table, child, base + 2 * page) == user::ModuleCommit::installed);

    // A zap of object page 2 clears it in both processes (and quiesces both);
    // page 0 stays.
    recording.quiesced.clear();
    auto zapped = table.zap(&object, 2, 1);
    CHECK(zapped && zapped.value() == 2);
    CHECK(!installed(parent, base + 2 * page) && !installed(child, base + 2 * page));
    CHECK(installed(parent, base) && installed(child, base));
    CHECK(recording.quiesced[parent] == 1 && recording.quiesced[child] == 1);
    // Another object's zap touches nothing.
    int unrelated = 0;
    CHECK(table.zap(&unrelated, 0, 0).value() == 0);

    // A file's zap clears all of its objects in every space, waits once for each
    // space, and leaves another file's mapping of the same object.
    {
        ModuleFile second{&buffer, nullptr, nullptr, 226, 0, 2, 0};
        const uptr far = base + 64 * page;
        const auto map = [&](const void* owner, uptr address, ModuleFile& by, void* shown)
        {
            CHECK(table.backend().reference(&by));
            CHECK(table.add(owner, address, 1, &by, shown, 0, 1));
            CHECK(fault(table, owner, address) == user::ModuleCommit::installed);
        };
        for (usize i = 0; i < 6; ++i)
        {
            map(i % 2 ? child : parent, far + i * page, second, &buffer.frames[i]);
        }
        map(parent, far + 6 * page, file, &buffer.frames[0]);
        recording.quiesced.clear();
        CHECK(table.zap_file(&second).value() == 6);
        for (usize i = 0; i < 6; ++i)
        {
            CHECK(!installed(i % 2 ? child : parent, far + i * page));
        }
        CHECK(installed(parent, far + 6 * page) && installed(parent, base) && installed(child, base));
        CHECK(recording.quiesced[parent] == 1 && recording.quiesced[child] == 1);
        for (const auto* owner : {parent, child})
        {
            CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                              { return table.remove(owner, far, far + 7 * page, pending, cursor); }));
        }
        buffer.closes = 0;
    }

    // A fault racing a zap: the module answered before the zap, the commit
    // sees the zap count moved and the fault asks again.
    buffer.frames[3] = 0x200000;
    int retries = 0;
    CHECK(
        fault(
            table,
            parent,
            base + 3 * page,
            &retries,
            [](Table& t)
            {
                static int object_key = 0;
                static_cast<void>(object_key);
                // Zap everything of the object (the buffer moved).
                CHECK(t.zap(t.area(0)->object, 0, 0));
            }
        )
        == user::ModuleCommit::installed
    );
    CHECK(retries == 1);
    CHECK(installed(parent, base + 3 * page, &frame) && frame == 0x200000);
    CHECK(!installed(parent, base) && !installed(child, base)); // The zap of everything cleared page 0 too.

    // munmap of the middle splits the parent's area: head pages [0, 1), tail
    // [3, 4) with its own map_open; the cut page loses its translation.
    CHECK(fault(table, parent, base + page) == user::ModuleCommit::installed);
    CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                      { return table.remove(parent, base + page, base + 3 * page, pending, cursor); }));
    CHECK(buffer.opens == 2 && buffer.closes == 0 && table.areas_of(parent) == 2);
    CHECK(!installed(parent, base + page) && installed(parent, base + 3 * page));
    CHECK(!table.prepare(parent, base + 2 * page));
    auto tail = table.prepare(parent, base + 3 * page);
    CHECK(tail && tail->page == 3);
    CHECK(table.finish(*tail));
    // Trimming the tail's front: nothing is left of it, so it closes.
    CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                      { return table.remove(parent, base + 3 * page, base + 4 * page, pending, cursor); }));
    CHECK(buffer.closes == 1 && table.areas_of(parent) == 1);

    // mprotect: a cut is refused, a whole area takes the access and its
    // translations go.
    CHECK(fault(table, child, base + page) == user::ModuleCommit::installed);
    {
        Table::Pending pending;
        CHECK(table.protect(child, base, base + page, 1, pending).status().code() == StatusCode::invalid_argument);
        auto met = table.protect(child, base, base + 4 * page, arch::execution::page_read, pending);
        CHECK(met && met.value());
        CHECK(pending.run(table));
        CHECK(!installed(child, base + page));
    }

    // A read-only area stays one, also behind a cut; other changes are fine.
    {
        const int reader{};
        take();
        CHECK(table.add(&reader, base, 3, &file, &object, 0, arch::execution::page_read, true));
        CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                          { return table.remove(&reader, base + page, base + 2 * page, pending, cursor); }));
        CHECK(table.areas_of(&reader) == 2);
        Table::Pending pending;
        constexpr u8 both = arch::execution::page_read | arch::execution::page_write;
        for (const uptr at : {base, base + 2 * page})
        {
            CHECK(table.protect(&reader, at, at + page, both, pending).status().code() == StatusCode::denied);
            CHECK(table.protect(&reader, at, at + page, 0, pending).value());
            CHECK(table.protect(&reader, at, at + page, arch::execution::page_read, pending).value());
        }
        CHECK(pending.run(table) && table.detach(&reader));
        buffer.opens -= 1; // The counts below are of the other processes.
        buffer.closes -= 2;
    }

    // An area in a third process, then exit (child) and exec (parent):
    // every remaining area closes exactly once.
    take();
    CHECK(table.add(other, base, 2, &file, &object, 2, arch::execution::page_read));
    CHECK(fault(table, other, base + page) == user::ModuleCommit::installed);
    CHECK(installed(other, base + page, &frame) && frame == buffer.frames[3]);
    CHECK(fault(table, other, base + 2 * page) == user::ModuleCommit::failed);
    CHECK(table.detach(child));
    CHECK(table.detach(parent));
    CHECK(table.detach(other));
    CHECK(table.statistics().areas == 0);
    CHECK(buffer.closes == buffer.opens + 2); // Two adds, two copies.
    CHECK(recording.references.load() == 0);
    {
        const std::lock_guard guard(recording.lock);
        CHECK(recording.installed.empty());
    }

    // A full table refuses an add, a copy and a split before changing anything.
    usize made = 0;
    for (; made < user::module_mapping_owner_limit; ++made)
    {
        if (made == user::module_mapping_chunk)
        {
            CHECK(table.backend().pages_in_use == 1);
            table.backend().fail_growth = true;
            CHECK(!table.add(other, base + made * 4 * page, 3, &file, &object, 0, 1));
            CHECK(!table.reserve(other, base, base + 3 * page));
            Table::Pending calls;
            usize at = 0;
            CHECK(!table.remove(other, base + page, base + 2 * page, calls, at));
            const auto pinned = table.prepare(other, base + page);
            CHECK(pinned && table.finish(*pinned));
            table.backend().fail_growth = false;
        }
        take();
        CHECK(table.add(other, base + made * 4 * page, 3, &file, &object, 0, 1));
    }
    take();
    CHECK(table.add(other, 0x70000000, 1, &file, &object, 0, 1).status().code() == StatusCode::no_memory);
    CHECK(table.backend().put(&file));
    usize cursor = 0;
    Table::Pending pending;
    CHECK(table.remove(other, base + page, base + 2 * page, pending, cursor).status().code() == StatusCode::no_memory);
    CHECK(made >= 512 && table.statistics().areas == made);
    CHECK(!table.reserve(other, 0x70000000, 0x70000000 + page));
    const auto spare = table.reserve(child, base, base + page);
    CHECK(spare);
    table.cancel(spare.value());
    int owners[user::module_mapping_capacity / user::module_mapping_owner_limit - 1]{};
    for (auto& owner : owners)
    {
        CHECK(table.drain([&](Table::Pending& calls, usize& at) { return table.copy(other, &owner, calls, at); }));
    }
    CHECK(table.copy(other, child, pending, cursor).status().code() == StatusCode::no_memory);
    CHECK(table.statistics().areas == user::module_mapping_capacity);
    // A replacement has room in a full table, also while a fault keeps the
    // slot of the area that goes; a range without a whole area has none.
    CHECK(table.reserve(other, 0x70000000, 0x70000000 + page).status().code() == StatusCode::no_memory);
    CHECK(table.reserve(other, base + page, base + 2 * page).status().code() == StatusCode::no_memory);
    for (u32 round = 0; round < 2; ++round)
    {
        const auto ticket = round ? table.prepare(other, base) : std::nullopt;
        const auto slot = table.reserve(other, base, base + 3 * page);
        CHECK(slot);
        CHECK(table.drain([&](Table::Pending& calls, usize& at)
                          { return table.remove(other, base, base + 3 * page, calls, at); }));
        take();
        table.fill(slot.value(), base, 3, &file, &object, 0, 1, false);
        CHECK(table.statistics().areas == user::module_mapping_capacity);
        take();
        CHECK(table.add(other, 0x70000000, 1, &file, &object, 0, 1).status().code() == StatusCode::no_memory);
        CHECK(table.backend().put(&file));
        CHECK(!ticket || table.finish(*ticket));
    }
    // Exit drains far more areas than one pending batch holds.
    const auto closes_before = buffer.closes.load();
    CHECK(table.detach(other));
    for (auto& owner : owners)
    {
        CHECK(table.detach(&owner));
    }
    CHECK(table.backend().pages_in_use == 0);
    CHECK(buffer.closes == closes_before + user::module_mapping_capacity);
    CHECK(recording.references.load() == 0 && table.statistics().areas == 0);
}

void shared_slots()
{
    Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    int owners[9]{};
    constexpr uptr base = 0x40000000;
    for (auto& owner : owners)
    {
        // Keep one slot in each page a full address space used.
        for (usize i = 0; i < user::module_mapping_owner_limit; ++i)
        {
            CHECK(table.backend().reference(&file));
            CHECK(table.add(&owner, base + i * page, 1, &file, &buffer, 0, 1));
        }
        CHECK(!table.reserve(&owner, base - page, base));
        for (usize i = 0; i < user::module_mapping_owner_limit; i += user::module_mapping_chunk)
        {
            CHECK(table.drain(
                [&](auto& calls, usize& at)
                {
                    return table.remove(
                        &owner,
                        base + (i + 1) * page,
                        base + (i + user::module_mapping_chunk) * page,
                        calls,
                        at
                    );
                }
            ));
        }
        CHECK(table.areas_of(&owner) == 16);
    }
    auto ticket = table.prepare(owners, base);
    CHECK(ticket);
    table.backend().fail_growth = true;
    auto slot = table.reserve(child, base, base + page);
    CHECK(slot && table.areas_of(child) == 0);
    table.cancel(slot.value());
    for (auto& owner : owners)
    {
        CHECK(table.detach(&owner));
    }
    CHECK(table.backend().pages_in_use == 1 && table.finish(*ticket));
    CHECK(!table.backend().pages_in_use && !recording.references);
}

void owner_lookup()
{
    struct Guarded : RecordingBackend
    {
        void* last{};
        void* first_child{};
        void* full{};
        bool copying{};

        void* allocate_page()
        {
            // Once a batch grows past a full child page it must not recount it.
            if (first_child)
            {
                full = first_child;
                CHECK(mprotect(full, page, PROT_NONE) == 0);
            }
            last = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(last != MAP_FAILED);
            if (copying && !first_child)
            {
                first_child = last;
            }
            ++pages_in_use;
            return last;
        }

        void release_page(void* storage)
        {
            CHECK(munmap(storage, page) == 0);
            --pages_in_use;
        }
    };

    user::ModuleMappingTable<Guarded> table;
    auto& backend = table.backend();
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    alignas(256) u32 owners[3]{};
    constexpr uptr base = 0x40000000;
    constexpr usize count = user::module_mapping_chunk;
    for (usize i = 0; i < count; ++i)
    {
        CHECK(backend.reference(&file));
        CHECK(table.add(&owners[0], base + i * page, 1, &file, &buffer, 0, 1, false, 10 + i % 2));
    }
    void* unrelated = backend.last;
    CHECK(mprotect(unrelated, page, PROT_NONE) == 0);
    for (usize i = 0; i < 2 * count; ++i)
    {
        CHECK(backend.reference(&file));
        CHECK(table.add(&owners[1], base + i * page, 1, &file, &buffer, 0, 1, false, 12));
    }
    auto ticket = table.prepare(&owners[1], base);
    CHECK(ticket && table.finish(*ticket));
    backend.copying = true;
    CHECK(table.drain(
        [&](auto& calls, usize& at)
        {
            auto result = table.copy(&owners[1], &owners[2], calls, at, 12);
            if (backend.full && backend.copying)
            {
                CHECK(mprotect(backend.full, page, PROT_READ | PROT_WRITE) == 0);
                backend.copying = false;
            }
            return result;
        }
    ));
    CHECK(backend.full && table.areas_of(&owners[2]) == 2 * count);
    CHECK(mprotect(unrelated, page, PROT_READ | PROT_WRITE) == 0);
    for (auto& owner : owners)
    {
        CHECK(table.detach(&owner));
    }
    CHECK(!backend.pages_in_use && !recording.references);
}

void mapping_allowances()
{
    Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    constexpr u32 uid = 1001;
    constexpr uptr base = 0x40000000;
    constexpr usize count = user::module_mapping_owner_limit;
    static_assert(
        user::module_mapping_user_limit == 2 * count && user::module_mapping_user_limit < user::module_mapping_capacity
    );
    const auto copy = [&](const void* owner, u32 user)
    { return table.drain([&](auto& calls, usize& at) { return table.copy(parent, owner, calls, at, user); }); };
    for (usize i = 0; i < count; ++i)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(parent, base + i * 4 * page, 3, &file, &buffer, 0, 1, false, uid));
    }
    CHECK(copy(child, uid));
    CHECK(!copy(other, uid) && !table.areas_of(other));
    CHECK(!table.add(other, base, 1, &file, &buffer, 0, 1, false, uid));
    CHECK(!table.reserve(other, base, base + page, uid));
    auto replacement = table.reserve(child, base, base + 3 * page, uid);
    CHECK(replacement);
    table.cancel(replacement.value());
    const auto cut = [&](uptr from, uptr to)
    { return table.drain([&](auto& calls, usize& at) { return table.remove(child, from, to, calls, at); }); };
    auto pin = table.prepare(child, base);
    CHECK(pin && cut(base, base + 3 * page));
    CHECK(!table.reserve(other, base, base + page, uid));
    CHECK(table.finish(*pin));
    auto last = table.reserve(other, base, base + page, uid);
    CHECK(last && !cut(base + 5 * page, base + 6 * page));
    table.cancel(last.value());
    CHECK(cut(base + 5 * page, base + 6 * page));
    CHECK(!table.reserve(other, base, base + page, uid));
    int peer{}, compositor{};
    CHECK(copy(other, uid + 1) && copy(&peer, uid + 1));
    CHECK(!table.reserve(&compositor, base, base + page, 0));
    // Even with ordinary slots full, a compositor can map one full scene.
    for (usize i = 0; i < user::module_mapping_compositor_reserve; ++i)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(&compositor, base + i * page, 1, &file, &buffer, 0, 1, true, uid, true));
    }
    CHECK(!table.reserve(&compositor, base - page, base, uid, true));
    // Both users and the compositor are full. Only direct service picture grants qualify.
    int service_picture{}, forked{};
    for (usize i = 0; i < user::module_mapping_service_picture_reserve; ++i)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(&service_picture, base + i * page, 1, &file, &buffer, 0, 1, false, uid, false, true));
    }
    CHECK(!table.reserve(&service_picture, base - page, base, uid, false, true));
    CHECK(!table.reserve(&service_picture, base, base + page, uid));
    CHECK(!table.drain([&](auto& calls, usize& at) { return table.copy(&service_picture, &forked, calls, at); }));
    auto fixed = table.reserve(&service_picture, base, base + page, uid, false, true);
    CHECK(fixed);
    table.cancel(fixed.value());
    auto held = table.prepare(&service_picture, base);
    CHECK(
        held
        && table.drain([&](auto& calls, usize& at)
                       { return table.remove(&service_picture, base, base + page, calls, at); })
    );
    CHECK(!table.reserve(&service_picture, base, base + page, uid, false, true));
    CHECK(table.finish(*held));
    auto again = table.reserve(&service_picture, base, base + page, uid, false, true);
    CHECK(again);
    table.cancel(again.value());
    CHECK(table.detach(&service_picture));
    CHECK(table.detach(&compositor) && table.detach(&peer) && table.detach(other));
    CHECK(table.detach(parent) && table.detach(child) && !recording.references);
}

// All owners must lose the translation before the first wait, even at capacity.
void shared_view_zap()
{
    Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    constexpr uptr base = 0x40000000;
    std::array<int, sched::max_processes> owners{};
    for (auto& owner : owners)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(&owner, base, 1, &file, &buffer, 0, 1));
        CHECK(fault(table, &owner, base) == user::ModuleCommit::installed);
    }
    auto late = table.prepare(&owners.back(), base);
    CHECK(late);
    recording.quiesced.clear();
    table.backend().fail_growth = true;
    table.backend().on_quiesce = [&] { CHECK(recording.installed.empty()); };
    CHECK(table.zap(&buffer, 0, 0).value() == owners.size());
    CHECK(recording.quiesced.size() == 1 && recording.quiesced[nullptr] == 1);
    CHECK(table.commit(*late, {}) == user::ModuleCommit::stale && table.finish(*late));
    for (auto& owner : owners)
    {
        CHECK(table.detach(&owner));
    }
    CHECK(!recording.references && !table.backend().pages_in_use);
}

// First fit among areas whose slots say nothing about their order.
void placement()
{
    Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    constexpr uptr base = 0x40000000;
    const auto add = [&](const void* owner, uptr address, usize pages)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(owner, address, pages, &file, &buffer, 0, 1));
    };
    usize passes = 0;
    const auto place = [&](const void* owner, uptr from, usize size)
    {
        for (;; ++passes)
        {
            const uptr next = table.past(owner, from, size);
            if (next == from)
            {
                return from;
            }
            CHECK(next > from);
            from = next;
        }
    };
    // A dense run, filled from its end: one area a pass before.
    constexpr usize run = 1000;
    for (usize i = run; i--;)
    {
        add(parent, base + i * page, 1);
    }
    add(child, base + 2 * run * page, 1); // Another space's areas do not matter.
    CHECK(place(parent, base, page) == base + run * page && passes <= run / 32 + 1);
    CHECK(place(parent, base - page, page) == base - page && place(parent, base - page, 2 * page) == base + run * page);
    CHECK(place(child, base, page) == base);
    CHECK(table.detach(parent) && table.detach(child));

    std::mt19937 random(9);
    for (usize round = 0; round < 200; ++round)
    {
        std::array<bool, 400> taken{};
        for (usize tries = 0; tries < 150; ++tries)
        {
            const usize at = random() % 390, pages = 1 + random() % 4;
            if (std::none_of(&taken[at], &taken[at + pages], [](bool used) { return used; }))
            {
                std::fill(&taken[at], &taken[at + pages], true);
                add(parent, base + at * page, pages);
            }
        }
        for (const usize pages : {usize{1}, usize{2}, usize{5}, usize{20}})
        {
            const usize from = random() % 100;
            usize expected = from;
            for (usize at = from; at < expected + pages && at < taken.size(); ++at)
            {
                expected = taken[at] ? at + 1 : expected;
            }
            CHECK(place(parent, base + from * page, pages * page) == base + expected * page);
        }
        CHECK(table.detach(parent));
    }
    CHECK(!recording.references);
}

void split_during_zap()
{
    Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    constexpr uptr base = 0x40000000;
    int owners[8]{};
    const auto add = [&](const void* owner, uptr address, void* object)
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(owner, address, 3, &file, object, 0, 1));
    };
    for (usize i = 0; i < user::module_mapping_chunk; ++i)
    {
        add(parent, base + (i + 1) * 4 * page, nullptr);
    }
    for (auto& owner : owners)
    {
        add(&owner, base, &buffer);
    }
    add(parent, base, &buffer);
    const auto cut = [&](uptr from, uptr to)
    { CHECK(table.drain([&](auto& calls, usize& at) { return table.remove(parent, from, to, calls, at); })); };
    cut(base + 4 * page, base + 7 * page);
    CHECK(fault(table, parent, base + 2 * page) == user::ModuleCommit::installed);
    // The first quiesce used to leave the ninth root unvisited. Its tail takes slot zero.
    table.backend().on_quiesce = [&] { cut(base + page, base + 2 * page); };
    CHECK(table.zap(&buffer, 0, 0).value() == 9);
    CHECK(table.area(0) && table.area(0)->begin == base + 2 * page);
    CHECK(!installed(parent, base + 2 * page));
    for (auto& owner : owners)
    {
        CHECK(table.detach(&owner));
    }
    CHECK(table.detach(parent) && !recording.references);
}

void fault_pins()
{
    static Table table;
    Buffer buffer;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    int object{};
    constexpr uptr base = 0x50000000;
    CHECK(table.backend().reference(&file));
    CHECK(table.add(parent, base, 3, &file, &object, 0, arch::execution::page_read));
    auto first = table.prepare(parent, base);
    auto second = table.prepare(parent, base + 2 * page);
    CHECK(first && second);

    // Copies and split tails get their own mapping pin, never the fault pins.
    CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                      { return table.copy(parent, child, pending, cursor); }));
    CHECK(table.detach(child) && buffer.closes == 1);
    CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                      { return table.remove(parent, base + page, base + 2 * page, pending, cursor); }));
    CHECK(table.detach(parent) && buffer.closes == 2);
    CHECK(table.finish(*first) && buffer.closes == 2);

    // The address is free while the old slot is still pinned.
    CHECK(table.backend().reference(&file));
    auto replacement = table.add(parent, base, 3, &file, &object, 0, arch::execution::page_read);
    CHECK(replacement && replacement.value() != second->slot);
    CHECK(table.commit(*second, {}) == user::ModuleCommit::stale);
    CHECK(table.finish(*second) && buffer.closes == 3);

    // The last fault may also finish before the unmap quiesces its root.
    auto last = table.prepare(parent, base);
    CHECK(last);
    Table::Pending pending;
    usize cursor = 0;
    const auto removed = table.remove(parent, base, base + 3 * page, pending, cursor);
    CHECK(removed && removed.value());
    CHECK(pending.roots() == 1 && table.finish(*last) && buffer.closes == 3);
    CHECK(pending.run(table) && buffer.closes == 4 && recording.references == 0);
}

// The uniprocessor backends' cache of driver-backed pages
// (execution_spaces.hpp): per-space keys, replacement of a page, round-robin
// eviction of the oldest page when full, range clears and a whole-space purge.
void device_page_cache()
{
    static arch::execution::DevicePageCache<4> cache;
    const auto mapping = [](uptr address, uptr frame)
    { return arch::execution::PageMapping{address, frame, arch::execution::page_read, 0, 0}; };
    CHECK(cache.insert(1, mapping(0x40000000, 0x1000)).key == 0);
    CHECK(cache.insert(2, mapping(0x40000000, 0x2000)).key == 0);
    CHECK(
        cache.find(1, 0x40000123)->physical_address == 0x1000 && cache.find(2, 0x40000000)->physical_address == 0x2000
    );
    CHECK(!cache.find(3, 0x40000000) && !cache.find(1, 0x40001000));
    CHECK(cache.insert(1, mapping(0x40000000, 0x3000)).key == 0 && cache.live() == 2); // Same page: replaced.
    CHECK(cache.insert(1, mapping(0x40001000, 0x4000)).key == 0);
    CHECK(cache.insert(1, mapping(0x40002000, 0x5000)).key == 0 && cache.live() == 4);
    const auto evicted = cache.insert(1, mapping(0x40003000, 0x6000));
    CHECK(evicted.key == 1 && evicted.page.virtual_address == 0x40000000 && cache.evictions() == 1);
    CHECK(!cache.find(1, 0x40000000) && cache.find(1, 0x40003000));
    usize seen = 0;
    CHECK(cache.clear(1, 0x40001000, 2, [&](const auto&) { ++seen; }) == 2 && seen == 2);
    CHECK(!cache.find(1, 0x40001000) && !cache.find(1, 0x40002000) && cache.find(1, 0x40003000));
    CHECK(cache.clear(1, 0, 0, [](const auto&) {}) == 1 && cache.live() == 1 && cache.find(2, 0x40000000));
}

#if defined(OK_HOSTED_LOCK_MODEL)
// The last mapping owns the object independently of the open file.
void fault_during_last_unmap()
{
    struct SlowBuffer final : ModuleFileOperations
    {
        std::atomic<bool> entered{}, unmapped{};
        std::atomic<usize> closes{};
        smp::RankedSpinLock<smp::LockRank::window> lock;

        void release(ModuleFile&) override
        {
        }

        i64 fault(ModuleFile&, void*, u64, ModuleFault& answer) override
        {
            entered = true;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!unmapped)
            {
                CHECK(std::chrono::steady_clock::now() < deadline);
                std::this_thread::yield();
            }
            CHECK(closes == 0);
            answer.frame.address = 0x100000;
            return 0;
        }

        void map_close(ModuleFile&, void*) override
        {
            const decltype(lock)::Guard guard(lock);
            CHECK(unmapped);
            ++closes;
        }
    } buffer;

    static Table table;
    ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    constexpr uptr base = 0x60000000;
    CHECK(table.backend().reference(&file));
    CHECK(table.add(parent, base, 1, &file, &buffer, 0, arch::execution::page_read, true));
    test::race(
        2,
        [&](unsigned cpu)
        {
            if (cpu == 1)
            {
                int retries = 0;
                CHECK(fault(table, parent, base, &retries) == user::ModuleCommit::failed);
                CHECK(retries == 1);
                return;
            }
            while (!buffer.entered)
            {
                std::this_thread::yield();
            }
            CHECK(table.drain([&](Table::Pending& pending, usize& cursor)
                              { return table.remove(parent, base, base + page, pending, cursor); }));
            CHECK(!table.occupied(parent, base, base + page) && !table.prepare(parent, base));
            CHECK(buffer.closes == 0 && recording.references > 0);
            buffer.unmapped = true;
        }
    );
    CHECK(buffer.closes == 1 && recording.references == 0 && !installed(parent, base));
    CHECK(test::lock_violations() == 0);
}

// Host threads: faulting threads of two processes, a zapping thread and a
// thread that unmaps and remaps one process's area, over one object. No
// stale frame survives a zap that returned: the final zap leaves nothing.
void concurrent()
{
    static Table table;
    static Buffer buffer;
    static ModuleFile file{&buffer, nullptr, nullptr, 226, 0, 2, 0};
    int object = 0;
    const uptr base = 0x60000000;
    for (const void* owner : {parent, child})
    {
        CHECK(table.backend().reference(&file));
        CHECK(table.add(owner, base, 4, &file, &object, 0, 3));
    }
    std::atomic<usize> failures{0};
    test::race(
        4,
        [&](unsigned cpu)
        {
            for (int round = 0; round < 2000; ++round)
            {
                if (cpu <= 2)
                {
                    const auto result = fault(table, cpu == 1 ? parent : child, base + (round % 4) * page);
                    if (result == user::ModuleCommit::failed && cpu == 1)
                    {
                        continue; // Unmapped meanwhile.
                    }
                    if (result == user::ModuleCommit::failed)
                    {
                        ++failures;
                    }
                }
                else if (cpu == 3)
                {
                    if (!table.zap(&object, round % 4, 1))
                    {
                        ++failures;
                    }
                }
                else
                {
                    const bool ok = table
                                        .drain([&](Table::Pending& pending, usize& cursor)
                                               { return table.remove(parent, base, base + 4 * page, pending, cursor); })
                                        .ok();
                    if (!ok || !table.backend().reference(&file) || !table.add(parent, base, 4, &file, &object, 0, 3))
                    {
                        ++failures;
                    }
                }
            }
        }
    );
    CHECK(failures.load() == 0);
    CHECK(table.zap(&object, 0, 0));
    {
        const std::lock_guard guard(recording.lock);
        CHECK(recording.installed.empty());
    }
    CHECK(table.detach(parent) && table.detach(child));
    CHECK(buffer.closes == 2000 + 2 && recording.references.load() == 0);
    CHECK(test::lock_violations() == 0);
}
#endif
} // namespace

int main()
{
    device_page_cache();
    mappings();
    shared_slots();
    owner_lookup();
    mapping_allowances();
    placement();
    split_during_zap();
    shared_view_zap();
    fault_pins();
#if defined(OK_HOSTED_LOCK_MODEL)
    fault_during_last_unmap();
    concurrent();
    std::puts("module mapping race model: pass");
#endif
    std::puts("module mapping model: pass");
    return 0;
}

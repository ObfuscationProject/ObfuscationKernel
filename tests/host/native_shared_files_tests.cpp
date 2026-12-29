#include "ok/ipc/sysv.hpp"
#include "ok/smp/lock.hpp"

#include <functional>

namespace ok::user::native
{
// Per thread so the concurrent append model can use the same lock wrapper.
struct SharedFileWork
{
    using Lock = smp::FineLock<smp::LockRank::shared_files>;
    static inline thread_local usize holds{}, entries{}, old_entries{}, published{}, locked{}, longest{}, scans{},
        cleared{}, private_copies{};
    static inline thread_local bool held{};
    static inline thread_local std::function<void()> staged{};

    struct Guard
    {
        Lock::Guard guard;

        explicit Guard(Lock& lock)
            : guard(lock)
        {
            ++holds;
            held = true;
            locked = 0;
        }

        ~Guard()
        {
            held = false;
            if (locked > longest)
            {
                longest = locked;
            }
        }
    };

    static void visit(usize page)
    {
        ++entries;
        // Count even a read of a previous entry against the copy budget.
        old_entries += page < published;
        locked += held;
    }

    static void reset()
    {
        holds = entries = old_entries = published = locked = longest = scans = cleared = private_copies = 0;
    }
};
} // namespace ok::user::native

#define OK_HOSTED_SHARED_FILE_TEST
#include "ok/user/native_shared_files.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
using namespace ok;
using namespace ok::user::native;
static std::atomic<usize> checks{};
#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(value))                                                                                 \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value);                                           \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)
static_assert(!std::is_copy_constructible_v<SharedMemoryFiles>);
static_assert(!std::is_move_constructible_v<SharedMemoryFiles>);
static_assert(!std::is_copy_constructible_v<SharedMemoryFiles::Reservation>);
static_assert(std::is_nothrow_move_constructible_v<SharedMemoryFiles::Reservation>);

namespace ok::user::native
{
struct NativePagePoolFaultProbe
{
    static void refuse(NativePagePool& pool, memory::PhysicalFrame frame)
    {
        pool.refused_reference_ = frame;
        pool.refuse_reference_releases_ = 1;
    }
};

struct SharedMemoryFilesFaultProbe
{
    static void allocation(SharedMemoryFiles& store, usize after)
    {
        store.refuse_allocation_after_ = after;
    }

    static void staged_release(SharedMemoryFiles& store, bool refuse)
    {
        store.refuse_staged_release_ = refuse;
    }

    static void final_release(SharedMemoryFiles& store, bool refuse)
    {
        store.refuse_final_release_ = refuse;
    }
};
} // namespace ok::user::native

// The file table and index pages count against the object reserve.
template <usize Pages = 16, usize Reserve = 6>
struct Store
{
    alignas(4096) std::array<std::byte, Pages * 4096> backing{};
    memory::FrameAllocator frames;
    memory::FrameMetadataStorage<Pages> frames_metadata;
    NativePagePool pool;
    SharedMemoryFiles store;

    Store()
    {
        const memory::MemoryRegion region{
            reinterpret_cast<uptr>(backing.data()),
            backing.size(),
            memory::RegionType::usable
        };
        CHECK(frames.initialize({&region, 1}, 4096, frames_metadata.bytes));
        CHECK(pool.activate(frames, NativePagePool::Source::linker_reserved, Reserve));
        CHECK(store.bind(pool));
    }

    ~Store()
    {
        const auto ledger = store.ledger();
        CHECK(!ledger.files && !ledger.aliases && !ledger.retained_frames && !ledger.reserved_cells);
        CHECK(pool.used_count() == 0 && pool.free_count() == Pages);
    }

    SharedFileHandle file()
    {
        auto reservation = store.reserve("English buffer");
        CHECK(reservation);
        auto handle = reservation.value().publish();
        CHECK(handle);
        CHECK(!reservation.value().publish());
        return handle.value();
    }
};

using Fixture = Store<>;

template <class Kind = Fixture, class Function>
void test(Function function)
{
    alignas(Kind) static std::array<std::byte, sizeof(Kind)> storage{};
    auto& fixture = *::new (storage.data()) Kind;
    function(fixture);
    fixture.~Kind();
}

std::span<const std::byte> bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

using Work = SharedFileWork;
constexpr usize page_size = NativePagePool::page_size;
constexpr usize per_leaf = page_size / (sizeof(memory::PhysicalFrame) + sizeof(u16));

void large_file_work(Store<69632, 1024>& f)
{
    const auto file = f.file();
    constexpr usize small = 64 * 1024 * 1024 / page_size;
    constexpr usize large = 256 * 1024 * 1024 / page_size;
    std::array<std::byte, page_size> data{};
    const auto before = f.pool.allocations();
    Work::reset();
    for (usize page = 0; page < small; ++page)
    {
        Work::published = page;
        data.front() = std::byte(page);
        const auto done = f.store.append(file, data);
        CHECK(done && done.value().offset == page * page_size && done.value().count == page_size);
    }
    CHECK(!Work::old_entries && Work::entries <= 3 * small);
    CHECK(Work::holds == 2 * small && Work::longest <= 2);
    CHECK(f.pool.allocations() - before <= small + (small + per_leaf - 1) / per_leaf + 1);
    const auto holds = Work::holds, copies = Work::old_entries, longest = Work::longest;

    Work::reset();
    CHECK(f.store.resize(file, large * page_size));
    CHECK(Work::holds == 2 && !Work::longest);
    for (usize page : {usize{0}, per_leaf, small - 1, large - 1})
    {
        const auto frame = f.store.page(file, page).value();
        CHECK(*reinterpret_cast<std::byte*>(frame.address) == (page < small ? std::byte(page) : std::byte{}));
        Work::reset();
        CHECK(f.store.retain_alias(frame));
        const auto location = f.store.file_page(frame);
        CHECK(location && location.value().handle == file && location.value().page == page);
        CHECK(f.store.release_alias(frame) && Work::entries <= 8);
    }
    std::array<memory::PhysicalFrame, 2000> process{};
    for (auto& frame : process)
    {
        frame = f.pool.allocate_frame().value();
    }
    Work::reset();
    for (auto frame : process)
    {
        CHECK(!f.store.owns(frame) && f.pool.release_reference(frame));
    }
    CHECK(!Work::entries && !Work::scans);
    const auto visited = Work::entries;
    Work::reset();
    for (usize pass = 0; pass < 100; ++pass)
    {
        CHECK(!f.store.retirement_pending());
        CHECK(f.store.retry_retirement());
    }
    CHECK(!Work::scans);
    // Promote a full directory. Refuse the new root, branch, leaf and frame in turn.
    constexpr usize boundary = per_leaf * (page_size / sizeof(void*));
    if constexpr (boundary < large)
    {
        CHECK(f.store.resize(file, boundary * page_size));
        const auto last = f.store.page(file, boundary - 1).value();
        std::vector<memory::PhysicalFrame> held;
        while (auto frame = f.frames.allocate())
        {
            held.push_back(frame.value());
        }
        for (usize available = 0; available < 4; ++available)
        {
            CHECK(f.store.append(file, data).status().code() == StatusCode::no_memory);
            CHECK(f.frames.free_frames() == available && f.store.info(file).value().pages == boundary);
            CHECK(f.store.file_page(last).value().page == boundary - 1);
            CHECK(f.frames.release(held.back()));
            held.pop_back();
        }
        CHECK(f.store.append(file, data).value().offset == boundary * page_size);
        for (auto frame : held)
        {
            CHECK(f.frames.release(frame));
        }
    }
    CHECK(f.store.resize(file, per_leaf * page_size - 1));
    CHECK(f.pool.object_count() == 2 && f.pool.user_count() == per_leaf);
    CHECK(f.store.resize(file, 0) && f.pool.object_count() == 1);
    CHECK(f.store.release_description(file));
    std::printf(
        "growth_holds=%zu growth_max_locked_entries=%zu copied_entries_bound=%zu private_tables=%zu ",
        holds,
        longest,
        copies,
        visited
    );
}

void fragmented_growth(Store<1024, 32>& f)
{
    const auto file = f.file();
    std::vector<memory::PhysicalFrame> occupied;
    while (auto frame = f.frames.allocate())
    {
        occupied.push_back(frame.value());
    }
    for (usize i = 0; i < occupied.size(); i += 2)
    {
        CHECK(f.frames.release(occupied[i]));
    }
    CHECK(!f.pool.allocate_object_run(2));
    std::vector<std::byte> input(300 * page_size, std::byte{43});
    Work::reset();
    CHECK(f.store.write(file, 0, input).value() == input.size());
    CHECK(Work::holds == 2 && !Work::longest);
    input.resize(400 * page_size, std::byte{75});
    Work::reset();
    CHECK(f.store.write(file, 0, input).value() == input.size());
    CHECK(Work::holds <= 3 && !Work::longest);
    std::vector<std::byte> output(input.size());
    CHECK(f.store.read(file, 0, output).value() == input.size() && input == output);
    CHECK(f.store.release_description(file));
    for (usize i = 1; i < occupied.size(); i += 2)
    {
        CHECK(f.frames.release(occupied[i]));
    }
}

// Leave exactly n single frames for a write crossing the first directory
// boundary. Fail the data and metadata allocations in their actual order.
void allocation_boundaries(Store<512, 16>& f)
{
    const auto file = f.store.storage().create(f.store, "boundaries", 0, 0).value();
    const usize base = per_leaf - 1;
    const usize size = base * page_size - 10;
    CHECK(f.store.resize(file, size));
    const auto old = f.store.page(file, base - 1).value();
    CHECK(f.store.retain_alias(old));
    auto* tail = reinterpret_cast<std::byte*>(old.address);
    tail[page_size - 11] = tail[page_size - 1] = std::byte{42};
    std::vector<memory::PhysicalFrame> held;
    while (auto frame = f.frames.allocate())
    {
        held.push_back(frame.value());
    }
    std::array<std::byte, 3 * page_size> input{};
    input.fill(std::byte{19});
    for (usize available = 0; available < 5; ++available)
    {
        const auto before = f.pool.allocations();
        CHECK(f.store.write(file, size - 1, input).status().code() == StatusCode::no_memory);
        CHECK(f.pool.allocations() - before == available && f.frames.free_frames() == available);
        const auto info = f.store.info(file).value();
        CHECK(info.size == size && info.pages == base && info.aliases == 1);
        CHECK(tail[page_size - 11] == std::byte{42} && tail[page_size - 1] == std::byte{42});
        CHECK(f.store.owns(old) && f.store.file_page(old).value().page == base - 1);
        CHECK(f.store.mount_usage().used == base && !f.store.ledger_capacity() && !f.store.retirement_pending());
        CHECK(f.frames.release(held.back()));
        held.pop_back();
    }
    CHECK(f.store.write(file, size - 1, input).value() == input.size());
    CHECK(tail[page_size - 11] == std::byte{19} && tail[page_size - 1] == std::byte{19});
    CHECK(f.store.resize(file, 0).code() == StatusCode::busy && f.store.release_alias(old));
    CHECK(f.store.resize(file, 0) && !f.store.mount_usage().used && !f.store.owns(old));
    CHECK(f.store.release_description(file));
    for (auto frame : held)
    {
        CHECK(f.frames.release(frame));
    }
}

void mappings_during_growth(Store<1024, 64>& f)
{
    const auto file = f.store.storage().create(f.store, "mapped", 0, 0).value();
    CHECK(f.store.write(file, 0, bytes("old")));
    const auto first = f.store.page(file, 0).value();
    CHECK(f.store.retain_mapping(file, 1));
    Work::staged = [&]
    {
        auto& store = f.store;
        CHECK(store.info(file).value().size == 3 && !store.page(file, 1));
        std::array<std::byte, 3> data{};
        CHECK(store.read(file, 0, data).value() == 3 && !std::memcmp(data.data(), "old", 3));
        CHECK(store.retain_alias(first));
        // Move the file table while the growth still owns its unpublished tail.
        std::array<SharedFileHandle, 30> other{};
        for (auto& handle : other)
        {
            handle = f.file();
        }
        for (auto handle : other)
        {
            CHECK(store.release_description(handle));
        }
        CHECK(store.release_description(file));
    };
    CHECK(f.store.resize(file, 300 * page_size));
    CHECK(f.store.info(file).value().aliases == 1 && f.store.owns(first));
    CHECK(f.store.resize(file, 0).code() == StatusCode::busy);
    CHECK(f.store.release_alias(first) && f.store.mapped_file(file.slot) == file);
    Work::staged = [&] { CHECK(f.store.release_mapping(file.slot)); };
    CHECK(f.store.resize(file, 400 * page_size).code() == StatusCode::bad_descriptor);
    CHECK(!f.store.valid(file) && !f.store.mount_usage().used && !f.pool.used_count());
}

void ownership_and_retry(Fixture& f)
{
    const auto file = f.file();
    CHECK(f.store.resize(file, 2 * page_size));
    const auto first = f.store.page(file, 0).value();
    const auto tail = f.store.page(file, 1).value();
    CHECK(f.pool.is_shared(first.address) && !f.pool.retain_copy(first));
    CHECK(f.pool.file_location(first)->slot == file.slot && f.pool.file_location(first)->page == 0);
    for (bool placeholder : {true, false})
    {
        const auto other = f.pool.allocate_frame().value();
        CHECK(f.pool.mark_shared(other, placeholder) && f.pool.is_shared(other.address));
        CHECK(!f.store.owns(other) && !f.pool.file_location(other));
        CHECK(!f.pool.retain_copy(other) && f.pool.retain_shared(other));
        CHECK(f.pool.release_reference(other) && f.pool.release_reference(other));
    }
    NativePagePoolFaultProbe::refuse(f.pool, tail);
    CHECK(f.store.resize(file, page_size) && f.store.retirement_pending());
    CHECK(f.pool.valid(tail) && !f.pool.file_location(tail) && !f.store.owns(tail));
    Work::reset();
    CHECK(f.store.retry_retirement() && Work::scans && !f.store.retirement_pending());
    const auto reused = f.pool.allocate_frame().value();
    CHECK(reused.address == tail.address && !f.pool.file_location(reused) && !f.pool.is_shared(reused.address));
    CHECK(f.pool.release_reference(reused));
    CHECK(f.pool.pin(first) && f.store.release_description(file));
    CHECK(f.pool.valid(first) && !f.pool.file_location(first) && !f.store.retirement_pending());
    CHECK(f.pool.unpin(first));
}

void named_cost(Fixture& f)
{
    const auto storage = f.store.storage();
    Work::reset();
    const auto file = storage.create(f.store, "first", 20, 21).value();
    CHECK(Work::holds == 1 && !f.pool.object_count());
    std::array<std::byte, page_size> data;
    data.fill(std::byte{33});
    Work::reset();
    CHECK(f.store.write(file, 0, data).value() == page_size);
    CHECK(Work::holds == 2 && Work::entries == 1 && !Work::cleared);
    Work::reset();
    CHECK(f.store.write(file, 0, data).value() == page_size);
    CHECK(Work::holds == 1 && Work::entries == 1 && !Work::cleared && Work::private_copies == 1);
    const auto frame = f.store.page(file, 0).value();
    CHECK(f.pool.pin(frame) && f.store.write(file, 0, data).value() == page_size);
    CHECK(f.pool.unpin(frame) && Work::private_copies == 1);
    CHECK(f.store.write(file, 2 * page_size + 7, bytes("ok")).value() == 2);
    CHECK(Work::cleared == 2 * page_size - 2);
    CHECK(f.store.read(file, page_size + 9, data).value() == page_size);
    CHECK(data[page_size - 2] == std::byte{'o'} && data.back() == std::byte{'k'});
    for (usize i = 0; i < page_size - 2; ++i)
    {
        CHECK(data[i] == std::byte{});
    }
    const auto second = storage.create(f.store, "second", 1, 1).value();
    const auto third = storage.create(f.store, "third", 1, 1).value();
    CHECK(f.store.release_description(second) && f.store.release_description(file));
    const auto reused = storage.create(f.store, "again", 1, 1).value();
    CHECK(reused.slot == file.slot && !f.store.valid(file) && !f.store.info(reused).value().size);
    FixedString<256> name;
    u64 inode{};
    CHECK(f.store.describe(reused, name, inode) && name.view() == "again" && inode);
    CHECK(!f.store.describe(file, name, inode));
    CHECK(f.store.release_description(third) && f.store.release_description(reused));
    CHECK(!f.pool.object_count() && !f.pool.user_count());
}

template <usize Frames>
void segment_work(Store<Frames, 1024>& f)
{
    const auto limits = ipc::sysv::ShmLimits::from_pool(f.pool.user_capacity_count());
    const auto count = limits.shmmax / page_size;
    CHECK(Frames == 16384 ? count < 4096 : count >= 8192);
    const auto handle = f.file();
    CHECK(f.pool.reserve_user(f.pool.user_capacity_count() - count + 1));
    CHECK(!f.store.initialize_segment(handle, count));
    CHECK(f.pool.cancel_user(f.pool.user_capacity_count() - count + 1));
    CHECK(f.store.initialize_segment(handle, count));
    CHECK(f.pool.charged() == count && f.pool.reserved_count() == count && !f.pool.user_count());
    CHECK(!f.store.info(handle).value().allocated);
    CHECK(!f.store.resize(handle, page_size) && !f.store.punch(handle, 0, page_size));
    // Fill the maximum on a small machine. Leave holes in the large one.
    const auto touched = Frames == 16384 ? count : 2;
    for (usize i = 0; i < touched; ++i)
    {
        const auto index = count - 1 - i;
        const auto frame = f.store.page(handle, index).value();
        auto* word = reinterpret_cast<u32*>(frame.address);
        CHECK(!*word);
        *word = 42;
        CHECK(f.store.page(handle, index).value().address == frame.address && *word == 42);
    }
    CHECK(f.pool.user_count() == touched && f.pool.charged() == count);
    CHECK(f.store.info(handle).value().allocated == touched);
    CHECK(f.pool.reserve_user(f.pool.user_capacity_count() / 2));
    CHECK(f.pool.cancel_user(f.pool.user_capacity_count() / 2));
    CHECK(f.store.release_description(handle) && !f.pool.charged());
}

int main()
{
    test<Store<16384, 1024>>(segment_work<16384>);
    test<Store<69632, 1024>>(segment_work<69632>);
    test(
        [](Fixture& f)
        {
            const auto file = f.file();
            std::array<std::byte, page_size> data{};
            data.back() = std::byte{73};
            CHECK(f.store.write(file, 0, data).value() == page_size);
            data.back() = {};
            Work::reset();
            CHECK(f.store.read(file, 0, data).value() == page_size && data.back() == std::byte{73});
            CHECK(Work::holds == 1 && Work::entries == 1);
            CHECK(f.store.release_description(file));
        }
    );
    test<Store<64, 12>>(
        [](auto& f)
        {
            const auto file = f.file();
            std::array<std::byte, 65536> buffer{};
            CHECK(f.store.resize(file, buffer.size()));
            for (usize length : {1u, 4096u, 65536u})
            {
                const auto pages = (length + page_size - 1) / page_size;
                auto chunk = std::span{buffer}.first(length);
                chunk.back() = std::byte{71};
                Work::reset();
                CHECK(f.store.write(file, 0, chunk).value() == length);
                CHECK(Work::holds == 1 && Work::entries == pages);
                chunk.back() = {};
                Work::reset();
                CHECK(f.store.read(file, 0, chunk).value() == length && chunk.back() == std::byte{71});
                CHECK(Work::holds == 1 && Work::entries == pages);
                std::printf("RAM bytes=%zu read/write holds=%zu indices=%zu\n", length, Work::holds, Work::entries);
            }
            CHECK(f.store.release_description(file));
        }
    );
    test(named_cost);
    test(ownership_and_retry);
    test<Store<1024, 32>>(fragmented_growth);
    test<Store<512, 16>>(allocation_boundaries);
    test<Store<1024, 64>>(mappings_during_growth);
    test(
        [](Fixture& f)
        {
            const auto file = f.store.storage().create(f.store, "gap", 0, 0).value();
            CHECK(f.store.resize(file, 100));
            const auto page = f.store.page(file, 0).value();
            CHECK(f.store.retain_alias(page));
            auto* mapped = reinterpret_cast<std::byte*>(page.address);
            mapped[99] = mapped[200] = mapped[400] = mapped[4095] = std::byte{42};
            CHECK(f.store.write(file, 300, bytes("x")).value() == 1);
            CHECK(mapped[99] == std::byte{42} && mapped[200] == std::byte{} && mapped[300] == std::byte{'x'});
            CHECK(mapped[400] == std::byte{42} && f.store.resize(file, 401) && mapped[400] == std::byte{});
            SharedMemoryFilesFaultProbe::allocation(f.store, 1);
            CHECK(!f.store.resize(file, 5000) && mapped[4095] == std::byte{42});
            SharedMemoryFilesFaultProbe::allocation(f.store, ~usize{0});
            CHECK(f.store.write(file, 4999, bytes("y")).value() == 1);
            std::array<std::byte, 2> gap{};
            CHECK(f.store.read(file, 4095, gap).value() == 2 && gap[0] == std::byte{} && gap[1] == std::byte{});
            CHECK(mapped[300] == std::byte{'x'} && f.store.release_alias(page) && f.store.release_description(file));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto storage = f.store.storage();
            const auto file = storage.create(f.store, "named", 42, 42).value();
            CHECK(f.store.mount_usage().limit == 8 && !f.store.mount_usage().used);
            SharedMemoryFilesFaultProbe::allocation(f.store, 2);
            SharedMemoryFilesFaultProbe::staged_release(f.store, true);
            CHECK(f.store.resize(file, 4 * 4096).code() == StatusCode::no_memory);
            CHECK(f.store.mount_usage().used == 2 && !f.store.info(file).value().size);
            CHECK(f.store.retirement_pending() && !f.pool.file_location(*f.store.retained_frame(0)));
            SharedMemoryFilesFaultProbe::staged_release(f.store, false);
            CHECK(f.store.retry_retirement() && !f.store.mount_usage().used);
            SharedMemoryFilesFaultProbe::allocation(f.store, ~usize{0});
            const auto memfd = f.file();
            CHECK(f.store.resize(memfd, 6 * 4096));
            CHECK(!f.store.resize(file, 6 * 4096));
            CHECK(!f.store.mount_usage().used && f.pool.user_count() == 6);
            CHECK(f.store.release_description(memfd));
            CHECK(f.store.resize(file, 8 * 4096));
            CHECK(f.store.mount_usage().used == 8);
            SharedMemoryFilesFaultProbe::final_release(f.store, true);
            CHECK(!f.store.release_description(file));
            CHECK(f.store.mount_usage().used == 8 && f.store.retirement_pending());
            SharedMemoryFilesFaultProbe::final_release(f.store, false);
            CHECK(f.store.retry_retirement() && !f.store.mount_usage().used);
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 4096));
            CHECK(f.store.write(handle, 0, bytes("English Notes snapshot")).value() == 22);
            CHECK(f.store.add_seals(handle, 6));
            const auto frame = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(frame) && f.store.retain_alias(frame));
            CHECK(f.store.check_mapping_write(frame));
            // Alias ownership, rather than current protection bits, is the gate.
            CHECK(f.store.add_seals(handle, 8 | 1).code() == StatusCode::busy);
            CHECK(f.store.info(handle).value().seals == 6);
            CHECK(f.store.release_alias(frame));
            CHECK(f.store.add_seals(handle, 8).code() == StatusCode::busy);
            CHECK(f.store.info(handle).value().seals == 6);
            CHECK(f.store.release_alias(frame));
            CHECK(f.store.add_seals(handle, 8 | 16).code() == StatusCode::unsupported);
            CHECK(f.store.add_linux_seals(handle, 8 | 0x80000000u).code() == StatusCode::unsupported);
            CHECK(f.store.info(handle).value().seals == 6);
            CHECK(f.store.add_seals(handle, 8));
            CHECK(f.store.check_write(handle, 1).code() == StatusCode::permission);
            CHECK(f.store.write(handle, 0, bytes("Changed")).status().code() == StatusCode::permission);
            CHECK(f.store.check_write(handle, 0) && f.store.write(handle, 4096, {}).value() == 0);
            std::array<std::byte, 22> output{};
            CHECK(f.store.read(handle, 0, output).value() == output.size());
            CHECK(
                (std::string_view{reinterpret_cast<const char*>(output.data()), output.size()}
                 == "English Notes snapshot")
            );
            CHECK(f.store.retain_alias(frame));
            CHECK(f.store.add_seals(handle, 8));
            CHECK(f.store.info(handle).value().seals == 14);
            CHECK(f.store.check_mapping_write(frame).code() == StatusCode::denied);
            auto stale = frame;
            ++stale.generation;
            CHECK(f.store.check_mapping_write(stale).code() == StatusCode::bad_descriptor);
            CHECK(f.store.add_seals(handle, 1));
            CHECK(f.store.add_seals(handle, 8).code() == StatusCode::permission);
            CHECK(f.store.info(handle).value().seals == 15);
            CHECK(f.store.release_description(handle));
            CHECK(f.store.check_mapping_write(frame).code() == StatusCode::denied);
            CHECK(f.store.read(handle, 0, output).value() == output.size());
            CHECK(f.store.release_alias(frame));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 2 * 4096));
            CHECK(f.store.add_seals(handle, 6));
            const auto first = f.store.page(handle, 0).value();
            const auto second = f.store.page(handle, 1).value();
            CHECK(f.pool.pin_count(first).value() == 0 && f.pool.pin_count(second).value() == 0);
            auto stale = first;
            ++stale.generation;
            CHECK(f.pool.pin_count(stale).status().code() == StatusCode::invalid_argument);
            auto foreign = first;
            foreign.owner = nullptr;
            CHECK(!f.pool.pin_count(foreign));
            auto changed = first;
            changed.address = second.address;
            CHECK(!f.pool.pin_count(changed));
            // A fully discharged mapping can leave independent hardware-table
            // pins. Check every canonical file page before publishing any seal.
            CHECK(f.pool.pin(first) && f.pool.pin(second) && f.pool.pin(second));
            CHECK(f.store.info(handle).value().aliases == 0);
            CHECK(f.store.add_seals(handle, 8 | 1).code() == StatusCode::busy);
            CHECK(f.store.info(handle).value().seals == 6);
            CHECK(f.pool.unpin(first) && f.pool.unpin(second));
            CHECK(f.pool.pin_count(first).value() == 0 && f.pool.pin_count(second).value() == 1);
            CHECK(f.store.add_seals(handle, 8).code() == StatusCode::busy);
            CHECK(f.store.info(handle).value().seals == 6);
            CHECK(f.pool.unpin(second));
            CHECK(f.store.add_seals(handle, 8));
            CHECK(f.store.info(handle).value().seals == 14);
            CHECK(f.store.retain_alias(second) && f.pool.pin(second));
            CHECK(f.store.add_seals(handle, 8));
            CHECK(f.store.add_seals(handle, 1));
            CHECK(f.store.info(handle).value().seals == 15);
            CHECK(f.pool.unpin(second) && f.store.release_alias(second));
            CHECK(f.store.release_description(handle));
            CHECK(!f.pool.pin_count(first) && !f.pool.pin_count(second));
        }
    );
    test(
        [](Fixture& f)
        {
            auto reservation = f.store.reserve("cancel");
            CHECK(reservation);
            const auto stale = reservation.value().handle();
            SharedMemoryFiles::Reservation moved{std::move(reservation.value())};
            CHECK(!reservation.value().publish());
            moved.cancel();
            moved.cancel();
            CHECK(!f.store.valid(stale));
            const auto handle = f.file();
            CHECK(handle.slot == stale.slot && handle.generation != stale.generation);
            auto foreign = handle;
            ++foreign.owner;
            CHECK(!f.store.info(foreign));
            CHECK(!f.store.info(stale));
            CHECK(f.store.release_description(handle));
            CHECK(!f.store.valid(handle));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 64 * 4096).code() == StatusCode::no_memory);
            CHECK(f.store.info(handle).value().size == 0 && f.pool.user_count() == 0 && f.pool.object_count() == 1);
            CHECK(!f.store.ledger().reserved_cells && !f.store.ledger().retained_frames);
            CHECK(f.store.initialize_size(handle, 1) && f.store.info(handle).value().pages == 1);
            CHECK(f.store.initialize_size(handle, 0));
            CHECK(f.store.initialize_size(handle, 2 * 4096));
            CHECK(f.store.initialize_size(handle, 2 * 4096));
            CHECK(f.store.page(handle, 2).status().code() == StatusCode::invalid_argument);
            CHECK(!f.store.add_seals(handle, SharedMemoryFiles::seal_grow | 16));
            CHECK(f.store.info(handle).value().seals == 0);
            CHECK(f.store.add_seals(handle, SharedMemoryFiles::seal_grow | SharedMemoryFiles::seal_shrink));
            CHECK(f.store.initialize_size(handle, 4096).code() == StatusCode::permission);
            CHECK(f.store.initialize_size(handle, 3 * 4096).code() == StatusCode::permission);
            CHECK(f.store.add_seals(handle, SharedMemoryFiles::seal_seal));
            CHECK(f.store.add_seals(handle, 0).code() == StatusCode::permission);
            CHECK(f.store.release_description(handle));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 2 * 4096));
            CHECK(f.store.add_seals(handle, 6));
            const auto page = f.store.page(handle, 0).value();
            const auto second = f.store.page(handle, 1).value();
            CHECK(f.store.owns(page) && f.store.retain_alias(page) && f.store.retain_alias(page));
            CHECK(f.pool.reference_count(page.address) == 3 && f.store.info(handle).value().aliases == 2);
            auto* alias = reinterpret_cast<std::byte*>(page.address);
            alias[0] = std::byte{'A'};
            std::array<std::byte, 8> output{};
            CHECK(f.store.read(handle, 0, output).value() == output.size() && output[0] == std::byte{'A'});
            CHECK(f.store.write(handle, 4094, bytes("abcd")).value() == 4);
            CHECK(alias[4094] == std::byte{'a'} && alias[4095] == std::byte{'b'});
            CHECK(reinterpret_cast<const std::byte*>(second.address)[0] == std::byte{'c'});
            CHECK(f.store.write(handle, 8191, bytes("tail")).value() == 1);
            CHECK(f.store.read(handle, 8192, output).value() == 0);
            CHECK(f.store.write(handle, 8192, bytes("x")).status().code() == StatusCode::permission);
            auto changed = page;
            ++changed.generation;
            CHECK(!f.store.retain_alias(changed) && !f.store.release_alias(changed));
            CHECK(f.store.release_description(handle));
            CHECK(f.store.info(handle).value().aliases == 2 && !f.store.info(handle).value().description);
            CHECK(f.store.release_alias(page) && f.pool.reference_count(page.address) == 2);
            CHECK(f.store.release_alias(page) && !f.store.valid(handle));
            CHECK(!f.store.release_alias(page));
            const auto successor = f.file();
            CHECK(f.store.initialize_size(successor, 4096));
            CHECK(f.store.add_seals(successor, 6));
            const auto reused = f.store.page(successor, 0).value();
            CHECK(reused.address == page.address && reused.generation != page.generation);
            CHECK(!f.store.owns(page) && !f.store.release_alias(page));
            CHECK(f.store.release_description(successor));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            SharedMemoryFilesFaultProbe::allocation(f.store, 2);
            SharedMemoryFilesFaultProbe::staged_release(f.store, true);
            CHECK(f.store.initialize_size(handle, 3 * 4096).code() == StatusCode::no_memory);
            CHECK(f.store.info(handle).value().size == 0 && f.store.info(handle).value().description);
            CHECK(f.store.ledger().retained_frames == 2 && !f.store.ledger().reserved_cells);
            CHECK(f.pool.user_count() == 2);
            usize seen{};
            for (usize index = 0; index < f.store.ledger_capacity(); ++index)
            {
                if (const auto* frame = f.store.retained_frame(index))
                {
                    CHECK(
                        frame->owner == &f.frames && frame->generation && f.pool.reference_count(frame->address) == 1
                    );
                    CHECK(!f.store.owns(*frame) && !f.store.retain_alias(*frame));
                    ++seen;
                }
            }
            CHECK(seen == 2);
            SharedMemoryFilesFaultProbe::staged_release(f.store, false);
            CHECK(f.store.retry_retirement());
            CHECK(f.pool.user_count() == 0 && !f.store.ledger_capacity());
            SharedMemoryFilesFaultProbe::allocation(f.store, ~usize{0});
            CHECK(f.store.initialize_size(handle, 4096));
            CHECK(f.store.release_description(handle));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            // Page-index growth draws on the object reserve first.
            std::array<NativePagePool::Lease, 8> held{};
            usize count{};
            for (auto lease = f.pool.allocate_kernel_page(); lease; lease = f.pool.allocate_kernel_page())
            {
                held[count++] = std::move(lease.value());
            }
            const auto objects = f.pool.object_count();
            CHECK(f.store.initialize_size(handle, 4096).code() == StatusCode::no_memory);
            CHECK(
                f.store.info(handle).value().size == 0 && f.pool.user_count() == 0 && f.pool.object_count() == objects
            );
            CHECK(!f.store.ledger().reserved_cells && !f.store.ledger().retained_frames);
            while (count)
            {
                CHECK(f.pool.release_kernel_page(held[--count]));
            }
            CHECK(f.store.initialize_size(handle, 4096));
            SharedMemoryFilesFaultProbe::final_release(f.store, true);
            CHECK(!f.store.release_description(handle));
            CHECK(!f.store.valid(handle));
            CHECK(f.store.ledger().retiring_files == 1 && f.pool.user_count() == 1);
            const auto next = f.file();
            CHECK(next.slot != handle.slot);
            CHECK(f.store.release_description(next));
            CHECK(!f.store.retry_retirement() && f.store.retirement_pending());
            CHECK(f.store.ledger().retiring_files == 1);
            SharedMemoryFilesFaultProbe::final_release(f.store, false);
            CHECK(f.store.retry_retirement());
            CHECK(f.pool.used_count() == 0);
        }
    );
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 4096));
            CHECK(f.store.add_seals(handle, 6));
            const auto page = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(page));
            CHECK(f.pool.pin(page));
            CHECK(f.store.release_description(handle));
            CHECK(f.store.release_alias(page));
            CHECK(!f.store.valid(handle) && f.pool.pending_count() == 1 && f.pool.pinned_count() == 1);
            CHECK(f.pool.unpin(page));
            CHECK(f.pool.used_count() == 0);
        }
    );
    for (usize boundary = 0; boundary < 4; ++boundary)
    {
        for (bool retained : {false, true})
        {
            test(
                [&](Fixture& f)
                {
                    const auto handle = f.file();
                    SharedMemoryFilesFaultProbe::allocation(f.store, boundary);
                    SharedMemoryFilesFaultProbe::staged_release(f.store, retained);
                    CHECK(f.store.initialize_size(handle, 4 * 4096).code() == StatusCode::no_memory);
                    CHECK(f.store.info(handle).value().size == 0 && f.store.info(handle).value().description);
                    CHECK(!f.store.ledger().reserved_cells);
                    CHECK(f.store.ledger().retained_frames == (retained ? boundary : 0));
                    CHECK(f.pool.user_count() == (retained ? boundary : 0));
                    SharedMemoryFilesFaultProbe::staged_release(f.store, false);
                    CHECK(f.store.retry_retirement());
                    SharedMemoryFilesFaultProbe::allocation(f.store, ~usize{0});
                    CHECK(f.store.initialize_size(handle, 4 * 4096));
                    std::array<std::byte, 4 * 4096> output{};
                    output.fill(std::byte{0xff});
                    CHECK(f.store.read(handle, 0, output).value() == output.size());
                    for (auto value : output)
                    {
                        CHECK(value == std::byte{});
                    }
                    CHECK(f.store.release_description(handle));
                }
            );
        }
    }
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 4096));
            CHECK(f.store.add_seals(handle, 6));
            const auto page = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(page));
            CHECK(f.store.release_description(handle));
            SharedMemoryFilesFaultProbe::final_release(f.store, true);
            bool consumed{};
            CHECK(!f.store.release_alias(page, consumed) && consumed);
            CHECK(f.store.ledger().aliases == 0 && f.store.ledger().retiring_files == 1);
            consumed = true;
            CHECK(!f.store.release_alias(page, consumed) && !consumed);
            SharedMemoryFilesFaultProbe::final_release(f.store, false);
            CHECK(f.store.retry_retirement());
        }
    );
    // A write at or past the end grows the file (Linux memfd): the bytes
    // between are zero, mapped pages keep their frames and aliases, and a
    // refused growth changes nothing.
    test(
        [](Fixture& f)
        {
            const auto handle = f.file();
            std::array<std::byte, 3 * 4096> output{};
            CHECK(f.store.write(handle, 0, bytes("hello")).value() == 5 && f.store.info(handle).value().size == 5);
            CHECK(f.store.write(handle, 5, bytes(" memfd")).value() == 6 && f.store.info(handle).value().pages == 1);
            const auto first = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(first));
            CHECK(f.store.write(handle, 2 * 4096 - 2, bytes("abcd")).value() == 4);
            const auto grown = f.store.info(handle).value();
            CHECK(grown.size == 2 * 4096 + 2 && grown.pages == 3 && grown.aliases == 1);
            CHECK(
                f.store.page(handle, 0).value().address == first.address && f.pool.reference_count(first.address) == 2
            );
            // The mapping and the file are the same bytes.
            reinterpret_cast<std::byte*>(first.address)[0] = std::byte{'J'};
            CHECK(f.store.read(handle, 0, output).value() == grown.size);
            CHECK(
                std::memcmp(output.data(), "Jello memfd", 11) == 0
                && std::memcmp(output.data() + 2 * 4096 - 2, "abcd", 4) == 0
            );
            for (usize index = 11; index < 2 * 4096 - 2; ++index)
            {
                CHECK(output[index] == std::byte{});
            }
            CHECK(f.store.write(handle, 100 * 4096, bytes("x")).status().code() == StatusCode::no_memory);
            CHECK(!f.store.write(handle, ~usize{0}, bytes("xy")) && !f.store.write(handle, ~usize{0} - 1, bytes("x")));
            SharedMemoryFilesFaultProbe::allocation(f.store, 3);
            CHECK(f.store.write(handle, 2 * 4096 + 2, std::span{output}).status().code() == StatusCode::no_memory);
            CHECK(f.store.info(handle).value().size == grown.size && f.pool.user_count() == 3);
            SharedMemoryFilesFaultProbe::allocation(f.store, ~usize{0});
            const auto appended = f.store.append(handle, bytes("end"));
            CHECK(appended && appended.value().offset == grown.size && appended.value().count == 3);
            CHECK(
                !f.store.append(handle, bytes("end"), grown.size + 5)
                && f.store.append(handle, bytes("end"), grown.size + 6)
            );
            CHECK(f.store.append(handle, {}).value().count == 0);
            // F_SEAL_GROW: only bytes inside the file, page by page as in Linux.
            CHECK(f.store.resize(handle, 2 * 4096 + 100) && f.store.add_seals(handle, SharedMemoryFiles::seal_grow));
            CHECK(f.store.append(handle, bytes("x")).status().code() == StatusCode::permission);
            CHECK(f.store.write(handle, 2 * 4096 + 98, bytes("xyz")).status().code() == StatusCode::permission);
            CHECK(f.store.write(handle, 2 * 4096 + 97, bytes("xyz")).value() == 3);
            CHECK(f.store.write(handle, 4096, {output.data(), 2 * 4096}).value() == 4096);
            // F_SEAL_WRITE waits for the mapping, then refuses every write.
            CHECK(f.store.add_seals(handle, SharedMemoryFiles::seal_write).code() == StatusCode::busy);
            CHECK(f.store.release_alias(first) && f.store.add_seals(handle, SharedMemoryFiles::seal_write));
            CHECK(f.store.write(handle, 0, bytes("x")).status().code() == StatusCode::permission);
            CHECK(f.store.append(handle, bytes("x")).status().code() == StatusCode::permission);
            CHECK(f.store.info(handle).value().size == 2 * 4096 + 100 && f.store.release_description(handle));
        }
    );
    // Writers that grow one file from several CPUs wait for each other: every
    // append lands once and whole, no write reports a busy file, and a seal
    // stops growth for good.
    if constexpr (smp::concurrent_locks)
    {
        test<Store<64, 20>>(
            [](Store<64, 20>& f)
            {
                const auto handle = f.file();
                constexpr usize writers = 4, rounds = 400;
                std::vector<std::thread> threads;
                for (usize id = 0; id < writers; ++id)
                {
                    threads.emplace_back(
                        [&, id]
                        {
                            const smp::ScopedHostedCpu cpu{static_cast<smp::CpuId>(id)};
                            const std::string record(100, static_cast<char>('a' + id));
                            for (usize round = 0; round < rounds; ++round)
                            {
                                CHECK(f.store.append(handle, bytes(record)).value().count == record.size());
                            }
                        }
                    );
                }
                for (auto& thread : threads)
                {
                    thread.join();
                }
                threads.clear();
                CHECK(f.store.info(handle).value().size == writers * rounds * 100);
                std::array<usize, writers> seen{};
                for (usize offset = 0; offset < writers * rounds * 100; offset += 100)
                {
                    std::array<std::byte, 100> record{};
                    CHECK(f.store.read(handle, offset, record).value() == 100);
                    for (auto value : record)
                    {
                        CHECK(value == record[0]);
                    }
                    ++seen[std::to_integer<usize>(record[0]) - 'a'];
                }
                for (auto count : seen)
                {
                    CHECK(count == rounds);
                }
                std::atomic<usize> sealed_size{};
                threads.emplace_back(
                    [&]
                    {
                        const smp::ScopedHostedCpu cpu{0};
                        while (f.store.append(handle, bytes("grow until sealed")))
                        {
                        }
                    }
                );
                threads.emplace_back(
                    [&]
                    {
                        const smp::ScopedHostedCpu cpu{1};
                        CHECK(f.store.add_seals(handle, SharedMemoryFiles::seal_grow));
                        sealed_size = f.store.info(handle).value().size;
                    }
                );
                for (auto& thread : threads)
                {
                    thread.join();
                }
                CHECK(f.store.info(handle).value().size == sealed_size && f.store.release_description(handle));
            }
        );
    }
    // No fixed file count: the table grows past sixteen files, keeps every
    // handle valid and goes back to the pool once the last file retires.
    test<Store<24, 12>>(
        [](Store<24, 12>& f)
        {
            std::array<SharedFileHandle, 40> handles{};
            for (auto& handle : handles)
            {
                handle = f.file();
            }
            CHECK(f.store.ledger().files == handles.size() && f.pool.user_count() == 0 && f.pool.object_count());
            for (usize index = 0; index < handles.size(); ++index)
            {
                CHECK(f.store.valid(handles[index]) && handles[index].slot == index);
                if (index)
                {
                    CHECK(handles[index].generation > handles[index - 1].generation);
                }
            }
            for (auto handle : handles)
            {
                CHECK(f.store.release_description(handle));
            }
            CHECK(f.pool.object_count() == 0);
            for (auto handle : handles)
            {
                CHECK(!f.store.valid(handle));
            }
            const auto successor = f.file();
            CHECK(successor.slot == 0 && successor.generation > handles.back().generation);
            CHECK(f.store.release_description(successor));
        }
    );
    // No fixed page count: a file larger than the former 64-page bound maps,
    // reads back zeroed and retires every page and its index.
    test<Store<96, 8>>(
        [](Store<96, 8>& f)
        {
            const auto handle = f.file();
            CHECK(f.store.initialize_size(handle, 80 * 4096));
            CHECK(f.store.info(handle).value().pages == 80 && f.pool.user_count() == 80);
            CHECK(f.store.add_seals(handle, 6));
            const auto last = f.store.page(handle, 79).value();
            CHECK(f.store.retain_alias(last) && f.store.write(handle, 79 * 4096, bytes("tail")).value() == 4);
            std::array<std::byte, 4> output{};
            CHECK(f.store.read(handle, 79 * 4096, output).value() == 4 && output[0] == std::byte{'t'});
            CHECK(f.store.release_description(handle) && f.store.valid(handle));
            CHECK(f.store.release_alias(last) && !f.store.valid(handle));
            // A size the user quota cannot hold is refused before any allocation.
            const auto oversized = f.file();
            CHECK(f.store.initialize_size(oversized, 96 * 4096).code() == StatusCode::no_memory);
            CHECK(f.pool.user_count() == 0 && f.store.release_description(oversized));
        }
    );
    std::printf("PASS shared file owner ledger: ");
    test<Store<69632, 1024>>(large_file_work);
    std::printf("checks=%zu hosted=1 actual_native_alias=0 guest=0\n", checks.load());
}

static thread_local unsigned range_searches;
#define OK_FRAME_RANGE_SEARCH() ++range_searches
#include "../kernel/points/frame_allocator_checks.hpp"
#include "ok/memory/task_runs.hpp"
#undef OK_FRAME_RANGE_SEARCH
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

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

static_assert(!std::is_copy_constructible_v<memory::FrameAllocator>);
static_assert(!std::is_move_constructible_v<memory::FrameAllocator>);

void check_boundaries()
{
    memory::FrameAllocator frames;
    memory::FrameMetadataStorage<4, 4> metadata;
    CHECK(frames.total_frames() == 0 && frames.free_frames() == 0);
    CHECK(frames.allocate().status().code() == StatusCode::not_initialized);
    CHECK(!frames.release({}));
    CHECK(frames.initialize({}, 4096, metadata.bytes).code() == StatusCode::no_memory);
    const std::array fragments{
        memory::MemoryRegion{0, 1, memory::RegionType::usable},
        memory::MemoryRegion{1, 4095, memory::RegionType::usable},
        memory::MemoryRegion{0x3000, 0, memory::RegionType::reserved},
        memory::MemoryRegion{~uptr{0} - 8191, 8191, memory::RegionType::usable},
    };
    CHECK(frames.initialize(fragments, 4096, metadata.bytes));
    CHECK(frames.total_frames() == 2);
    auto zero = frames.allocate();
    auto high = frames.allocate();
    CHECK(zero && zero.value().address == 0);
    CHECK(high && high.value().address == ~uptr{0} - 8191);
    const std::array split{zero.value(), high.value(), zero.value()};
    range_searches = 0;
    CHECK(frames.visit_descriptors(split, [](auto&) { return Status{}; }) && range_searches == 3);
    CHECK(frames.release(zero.value()));
    CHECK(frames.release(high.value()));
    const std::array partial{memory::MemoryRegion{1, 4095, memory::RegionType::usable}};
    CHECK(frames.initialize(partial, 4096, metadata.bytes).code() == StatusCode::no_memory);
    CHECK(frames.total_frames() == 2 && frames.free_frames() == 2);
    const std::array large_pages{memory::MemoryRegion{4096, 16384, memory::RegionType::usable}};
    CHECK(frames.initialize(large_pages, 8192, metadata.bytes));
    auto large = frames.allocate();
    CHECK(large && large.value().address == 8192 && frames.total_frames() == 1);
    CHECK(frames.release(large.value()));
}

void check_capacity_and_foreign_handles()
{
    // Metadata is sized from the map: a map beyond the old fixed table works.
    constexpr usize frame_count = 16384 + 3;
    memory::FrameAllocator frames;
    memory::FrameAllocator other;
    static memory::FrameMetadataStorage<frame_count> metadata;
    static memory::FrameMetadataStorage<frame_count> other_metadata;
    const std::array regions{memory::MemoryRegion{0x1000, frame_count * 4096, memory::RegionType::usable}};
    CHECK(memory::FrameAllocator::metadata_bytes(regions, 4096).value() <= metadata.bytes.size());
    CHECK(frames.initialize(regions, 4096, metadata.bytes));
    CHECK(other.initialize(regions, 4096, other_metadata.bytes));
    CHECK(frames.total_frames() == frame_count);
    static std::array<memory::PhysicalFrame, frame_count> owned{};
    for (usize i = 0; i < owned.size(); ++i)
    {
        auto frame = frames.allocate();
        CHECK(frame && frame.value().address == 0x1000 + i * 4096);
        owned[i] = frame.value();
    }
    CHECK(frames.allocate().status().code() == StatusCode::no_memory);
    auto foreign = other.allocate();
    std::array<memory::PhysicalFrame, 16> batch;
    std::copy_n(owned.begin(), batch.size(), batch.begin());
    const auto inspect = [&] { return frames.visit_descriptors(batch, [](auto&) { return Status{}; }); };
    range_searches = 0;
    CHECK(inspect() && range_searches == 1);
    batch.back().address = batch.front().address;
    CHECK(!inspect());
    batch.back() = owned[15];
    ++batch.back().generation;
    CHECK(!inspect());
    batch.back() = foreign.value();
    CHECK(!inspect());
    batch.back().index = ~usize{0};
    CHECK(!inspect());
    CHECK(foreign && !frames.release(foreign.value()) && !other.release(owned[0]));
    CHECK(frames.free_frames() == 0 && other.free_frames() == frame_count - 1);
    CHECK(other.release(foreign.value()));
    for (auto frame : owned)
    {
        CHECK(frames.release(frame));
    }
    CHECK(frames.free_frames() == frame_count);
    // Many disjoint ranges need range metadata, not a fixed range table.
    std::array<memory::MemoryRegion, 65> fragmented{};
    for (usize i = 0; i < fragmented.size(); ++i)
    {
        fragmented[i] = {i * 8192, 4096, memory::RegionType::usable};
    }
    memory::FrameMetadataStorage<65, 65> fragmented_metadata;
    memory::FrameMetadataStorage<65, 1> short_metadata;
    CHECK(frames.initialize(fragmented, 4096, short_metadata.bytes).code() == StatusCode::no_memory);
    CHECK(frames.free_frames() == frame_count);
    CHECK(frames.initialize(fragmented, 4096, fragmented_metadata.bytes));
    CHECK(frames.total_frames() == 65 && frames.ranges().size() == 65);
    auto last = frames.handle_at(64);
    CHECK(!last);
    usize taken = 0;
    while (auto frame = frames.allocate())
    {
        CHECK(frame.value().address == taken * 8192);
        ++taken;
    }
    CHECK(taken == 65);
}

void check_map_order_and_reference_oracle()
{
    // Compare against a byte coverage oracle, including sub-page overlaps.
    constexpr usize page_size = 16;
    constexpr usize byte_count = 1024;
    u32 random = 0x27182818;
    auto next_random = [&]
    {
        random = random * 1664525u + 1013904223u;
        return random;
    };
    memory::FrameAllocator frames;
    memory::FrameMetadataStorage<byte_count / page_size, 12> metadata;
    for (usize trial = 0; trial < 200; ++trial)
    {
        std::array<memory::MemoryRegion, 12> regions{};
        std::array<bool, byte_count> usable{};
        std::array<bool, byte_count> reserved{};
        for (auto& region : regions)
        {
            region.base = next_random() % byte_count;
            region.size = next_random() % (byte_count - region.base + 1);
            region.type = next_random() % 4 == 0 ? memory::RegionType::reserved : memory::RegionType::usable;
            for (usize byte = region.base; byte < region.base + region.size; ++byte)
            {
                (region.type == memory::RegionType::usable ? usable : reserved)[byte] = true;
            }
        }
        std::array<uptr, byte_count / page_size> expected{};
        usize count = 0;
        for (usize page = 0; page < byte_count; page += page_size)
        {
            bool available = true;
            for (usize byte = page; byte < page + page_size; ++byte)
            {
                available &= usable[byte] && !reserved[byte];
            }
            if (available)
            {
                expected[count++] = page;
            }
        }
        for (usize order = 0; order < 2; ++order)
        {
            auto status = frames.initialize(regions, page_size, metadata.bytes);
            if (count == 0)
            {
                CHECK(status.code() == StatusCode::no_memory);
            }
            else
            {
                CHECK(status && frames.total_frames() == count);
                std::array<memory::PhysicalFrame, byte_count / page_size> owned{};
                for (usize i = 0; i < count; ++i)
                {
                    auto frame = frames.allocate();
                    CHECK(frame && frame.value().address == expected[i]);
                    owned[i] = frame.value();
                }
                CHECK(frames.allocate().status().code() == StatusCode::no_memory);
                for (usize i = 0; i < count; ++i)
                {
                    CHECK(frames.release(owned[i]));
                }
            }
            std::reverse(regions.begin(), regions.end());
        }
    }
}

#if defined(OK_HOSTED_LOCK_MODEL)
void local_frame_reuse()
{
    constexpr usize count = 64 * 1024 * 1024 / 4096;
    static memory::FrameMetadataStorage<count> metadata;
    memory::FrameAllocator frames;
    const memory::MemoryRegion region{0x100000, count * 4096, memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    {
        memory::ChargeAccount account;
        CHECK(account.set_limit(32));
        frames.run_charges = frames.run_ranges = 0;
        const auto run = frames.allocate_contiguous(20, account, 4096);
        CHECK(run && frames.run_charges == 1 && account.used() == 20 && frames.free_frames() == count - 20);
        for (usize i = 0; i < 20; ++i)
        {
            auto token = frames.handle_at(run.value().index + i);
            CHECK(token && token.value().generation == run.value().generation + i);
        }
        CHECK(frames.release_contiguous(run.value(), 20, account) && frames.run_ranges == 1);
        CHECK(!account.used() && frames.free_frames() == count && !frames.live(run.value()));
    }
    std::array<memory::PhysicalFrame, 8> old{};
    for (auto& frame : old)
    {
        frame = frames.allocate().value();
    }
    test::race(8, [&](unsigned cpu) { CHECK(frames.release(old[cpu - 1])); });
    CHECK(frames.free_frames() == count);
    {
        const smp::ScopedHostedCpu cpu{8};
        auto reused = frames.allocate();
        CHECK(reused && reused.value().index == old.back().index && !frames.live(old.back()));
        CHECK(frames.release(reused.value()));
    }
    memory::ChargeAccount account;
    auto run = frames.allocate_contiguous(count, account);
    CHECK(run && !frames.free_frames());
    CHECK(frames.release_contiguous(run.value(), count, account));
    auto borrowed = frames.allocate_contiguous(8, account);
    CHECK(borrowed && borrowed.value().index == 0);
    test::race(
        8,
        [&](unsigned)
        {
            auto frame = frames.allocate();
            CHECK(frame && frame.value().index >= 8);
            CHECK(frames.release(frame.value()));
        }
    );
    CHECK(frames.release_contiguous(borrowed.value(), 8, account));
    CHECK(!account.used() && frames.free_frames() == count);
    const memory::MemoryRegion small{0x400000, 4096, memory::RegionType::usable};
    CHECK(frames.initialize({&small, 1}, 4096, metadata.bytes));
    const smp::ScopedHostedCpu cpu{8};
    auto reset = frames.allocate();
    CHECK(reset && reset.value().address == small.base && frames.release(reset.value()));
}

// Four CPUs allocate, tag and release frames at once, single and contiguous,
// while handle lookups run against stale handles. No frame may be handed out
// twice, every descriptor keeps its owner's tag, and the counts balance.
void check_concurrent_frames()
{
    constexpr usize count = 256;
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<count> metadata;
    const std::array regions{memory::MemoryRegion{0x100000, count * 4096, memory::RegionType::usable}};
    CHECK(frames.initialize(regions, 4096, metadata.bytes));
    static std::array<std::atomic<u32>, count> owner{};
    std::atomic<u64> duplicates{0}, lost{0}, stale_hits{0}, rounds{0};
    test::race(
        4,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 977u};
            memory::ChargeAccount account;
            std::array<memory::PhysicalFrame, 40> held{};
            memory::PhysicalFrame stale{};
            for (int round = 0; round < 3000; ++round)
            {
                usize taken = 0;
                const usize want = random.next() % held.size() + 1;
                for (; taken < want; ++taken)
                {
                    auto frame = frames.allocate();
                    if (!frame)
                    {
                        break;
                    }
                    if (owner[frame.value().index].exchange(cpu) != 0)
                    {
                        ++duplicates;
                    }
                    frames.descriptor(frame.value())->kind = static_cast<u8>(cpu);
                    held[taken] = frame.value();
                }
                // A contiguous run on every fourth round.
                memory::PhysicalFrame run{};
                const bool contiguous = random.next() % 4 == 0;
                if (contiguous)
                {
                    if (auto first = frames.allocate_contiguous(3, account); first)
                    {
                        run = first.value();
                        for (usize i = 0; i < 3; ++i)
                        {
                            if (owner[run.index + i].exchange(cpu) != 0)
                            {
                                ++duplicates;
                            }
                        }
                    }
                }
                if (stale.generation && frames.descriptor(stale) != nullptr)
                {
                    ++stale_hits;
                }
                for (usize i = 0; i < taken; ++i)
                {
                    const auto* descriptor = frames.descriptor(held[i]);
                    if (descriptor == nullptr || descriptor->kind != cpu)
                    {
                        ++lost;
                    }
                    owner[held[i].index].store(0);
                    CHECK(frames.release(held[i]));
                    stale = held[i];
                }
                if (run.generation)
                {
                    for (usize i = 0; i < 3; ++i)
                    {
                        owner[run.index + i].store(0);
                    }
                    CHECK(frames.release_contiguous(run, 3, account));
                }
                rounds.fetch_add(1);
            }
        }
    );
    CHECK(duplicates == 0 && lost == 0 && stale_hits == 0);
    CHECK(frames.free_frames() == frames.total_frames() && frames.used_frames() == 0);
    CHECK(test::lock_violations() == 0 && test::lock_checks() == 0);
    std::printf(
        "frame race cpus=4 rounds=%llu duplicates=0 lost=0 stale_hits=0\n",
        static_cast<unsigned long long>(rounds.load())
    );
}
#endif

void check_next_fit()
{
    static memory::FrameAllocator frames;
    memory::FrameMetadataStorage<16, 2> metadata;
    const std::array map{
        memory::MemoryRegion{0x10000, 10 * 4096, memory::RegionType::usable},
        memory::MemoryRegion{0x20000, 6 * 4096, memory::RegionType::usable}
    };
    CHECK(frames.initialize(map, 4096, metadata.bytes));
    memory::ChargeAccount account;
    auto first = frames.allocate_contiguous(4, account);
    CHECK(first && frames.release_contiguous(first.value(), 4, account));
    auto second = frames.allocate_contiguous(4, account);
    CHECK(second && second.value().index == 4);
    CHECK(frames.release_contiguous(second.value(), 4, account));
    auto crossed = frames.allocate_contiguous(9, account, 16384);
    CHECK(crossed && crossed.value().index == 0);
    CHECK(!frames.allocate_contiguous(7, account));
    CHECK(frames.release_contiguous(crossed.value(), 9, account));
    static memory::PhysicalFrame held;
    held = frames.allocate().value();
    memory::TaskRuns runs;
    CHECK(runs.bind(frames, 16, 6));
    static usize trims;
    runs.set_trim(
        []
        {
            ++trims;
            return frames.release(held);
        }
    );
    auto retried = runs.allocate_object_run(10, 4096, false);
    CHECK(retried && trims == 1 && runs.charged() == 10 && frames.free_frames() == 6);
    runs.set_trim(
        []
        {
            ++trims;
            return Status::success();
        }
    );
    CHECK(!runs.allocate_object_run(1, 4096, false) && trims == 2);
    CHECK(runs.release_object_run(retried.value(), 10) && !runs.charged());
}

int main()
{
    check_next_fit();
    CHECK(test::check_frame_allocator());
    CHECK(test::check_frame_allocator());
    check_boundaries();
    check_capacity_and_foreign_handles();
    check_map_order_and_reference_oracle();
#if defined(OK_HOSTED_LOCK_MODEL)
    local_frame_reuse();
    check_concurrent_frames();
    std::puts("PASS: runtime-sized physical frame bookkeeping, concurrent model (hosted model)");
#else
    std::puts("PASS: runtime-sized physical frame bookkeeping (hosted model)");
#endif
}

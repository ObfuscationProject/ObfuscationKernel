// Kernel memory for native modules (ok/memory/module_memory.hpp, GPU plan K1
// rows 1, 2 and 6) over host-backed RAM, plus the per-profile DMA policy
// tables of ok/arch/dma.hpp for all ten profiles. scope=model: bookkeeping
// and the cache-operation plan only; no device performs DMA and no cache
// instruction runs.

#include "ok/arch/dma.hpp"
#include "ok/memory/module_memory.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"
#endif

using namespace ok;
using namespace ok::memory;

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

constexpr usize page = 4096;
constexpr usize ram_pages = 256;

// Host-backed "RAM": frame addresses are host addresses (direct offset 0).
struct Fixture
{
    alignas(page * 16) std::array<std::byte, ram_pages * page> ram{};
    FrameMetadataStorage<ram_pages> metadata;
    FrameAllocator frames;
    SlabAllocator slab;
    ModuleMemory memory;

    explicit Fixture(usize slab_pages = 64)
    {
        const MemoryRegion region{reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable};
        CHECK(frames.initialize({&region, 1}, page, metadata.bytes));
        CHECK(slab.initialize(frames, slab_pages, 0));
        CHECK(memory.bind(frames, &slab, 0));
        CHECK(memory.open(0) && memory.open(1) && memory.open(2));
    }

    [[nodiscard]] usize free_with_slab() const
    {
        return frames.free_frames() + slab.page_account().used();
    }
};

bool zeroed(uptr address, usize size)
{
    const auto* bytes = reinterpret_cast<const unsigned char*>(address);
    for (usize i = 0; i < size; ++i)
    {
        if (bytes[i] != 0)
        {
            return false;
        }
    }
    return true;
}

// A non-coherent profile's policy that records every operation; its
// uncached alias is the address itself so the model can dereference it.
struct Recorded
{
    CacheOperation operation;
    uptr address;
    usize size;
};

std::vector<Recorded> recorded;
usize barriers = 0;

struct RecordingCache
{
    static constexpr bool coherent = false;

    static Result<uptr> uncached_alias(uptr address)
    {
        return address;
    }

    static Result<uptr> cached_alias(uptr address)
    {
        return address;
    }

    static void maintain(CacheOperation operation, uptr address, usize size)
    {
        recorded.push_back({operation, address, size});
    }

    static void barrier()
    {
        ++barriers;
    }
};

struct CoherentCache
{
    static constexpr bool coherent = true;

    static Result<uptr> uncached_alias(uptr address)
    {
        return address;
    }

    static Result<uptr> cached_alias(uptr address)
    {
        return address;
    }

    static void maintain(CacheOperation operation, uptr address, usize size)
    {
        recorded.push_back({operation, address, size});
    }

    static void barrier()
    {
        ++barriers;
    }
};

static_assert(DmaCachePolicy<RecordingCache> && DmaCachePolicy<CoherentCache>);
static_assert(DmaCachePolicy<arch::DmaCache<arch::Architecture::x86_64>>);
static_assert(DmaCachePolicy<arch::DmaCache<arch::Architecture::mips>>);

void binding()
{
    FrameAllocator unused;
    ModuleMemory memory;
    CHECK(memory.bind(unused, nullptr, 0).code() == StatusCode::not_initialized);
    CHECK(!memory.bound());
    CHECK(memory.allocate(0, 16, AllocationContext::kernel).status().code() == StatusCode::not_initialized);
    CHECK(memory.allocate_pages(0, 0, AllocationContext::kernel).status().code() == StatusCode::not_initialized);
    CHECK(memory.physical(0x1000, 1).status().code() == StatusCode::not_initialized);
    // Frames without a slab: pages work, the heap reports not_initialized.
    static Fixture fixture;
    ModuleMemory pages_only;
    CHECK(pages_only.bind(fixture.frames, nullptr, 0));
    CHECK(pages_only.allocate(0, 16, AllocationContext::kernel).status().code() == StatusCode::not_initialized);
    auto run = pages_only.allocate_pages(0, 0, AllocationContext::kernel);
    CHECK(run);
    CHECK(pages_only.bind(fixture.frames, nullptr, 0).code() == StatusCode::busy); // A module holds memory.
    CHECK(pages_only.put_pages(run.value()));
    CHECK(pages_only.clean(0));
    CHECK(pages_only.open(kernel_memory_slot + 1).code() == StatusCode::invalid_argument);
    CHECK(!pages_only.clean(kernel_memory_slot + 1));
}

void heap()
{
    static Fixture fixture;
    auto& memory = fixture.memory;
    const usize free_before = fixture.free_with_slab();
    constexpr std::array<usize, 9> sizes{1, 16, 24, 100, 512, 1024, 1025, 3000, 8192};
    std::array<void*, sizes.size()> objects{};
    usize charged = 0;
    for (usize i = 0; i < sizes.size(); ++i)
    {
        auto object = memory.allocate(0, sizes[i], i % 2 ? AllocationContext::atomic : AllocationContext::kernel);
        CHECK(object);
        objects[i] = object.value();
        CHECK(zeroed(reinterpret_cast<uptr>(objects[i]), sizes[i]));
        __builtin_memset(objects[i], static_cast<int>(0x40 + i), sizes[i]);
        charged += fixture.slab.charge_for(sizes[i]);
        CHECK(memory.usage(0).heap_bytes == charged && memory.usage(0).heap_objects == i + 1);
    }
    CHECK(!memory.clean(0) && memory.clean(1));
    CHECK(memory.open(0).code() == StatusCode::busy);
    // Refusals change nothing.
    CHECK(memory.allocate(0, 0, AllocationContext::kernel).status().code() == StatusCode::invalid_argument);
    CHECK(memory.allocate(0, 16, AllocationContext::boot).status().code() == StatusCode::invalid_argument);
    CHECK(
        memory.allocate(kernel_memory_slot + 1, 16, AllocationContext::kernel).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(memory.free(0, nullptr, 16).code() == StatusCode::invalid_argument);
    CHECK(!memory.free(0, objects[3], 8192));
    CHECK(!memory.free(1, objects[3], 100)); // Another module's account cannot cover it.
    CHECK(memory.usage(0).heap_bytes == charged && memory.usage(1).heap_bytes == 0);
    for (usize i = 0; i < sizes.size(); ++i)
    {
        const auto* bytes = static_cast<const unsigned char*>(objects[i]);
        for (usize b = 0; b < sizes[i]; ++b)
        {
            CHECK(bytes[b] == 0x40 + i);
        }
        CHECK(memory.free(0, objects[i], sizes[i]));
    }
    CHECK(!memory.free(0, objects[0], sizes[0])); // Double release.
    CHECK(memory.clean(0) && memory.usage(0).heap_objects == 0);
    CHECK(fixture.free_with_slab() == free_before);
}

void heap_limit()
{
    // The slab may hold 4 pages, so a module's heap account allows 16 KiB.
    static Fixture fixture(4);
    auto& memory = fixture.memory;
    auto first = memory.allocate(0, 3 * page, AllocationContext::kernel);
    CHECK(first);
    CHECK(memory.allocate(0, 2 * page, AllocationContext::kernel).status().code() == StatusCode::no_memory);
    CHECK(memory.free(0, first.value(), 3 * page));
    CHECK(memory.clean(0));
}

void pages()
{
    static Fixture fixture;
    auto& memory = fixture.memory;
    auto& frames = fixture.frames;
    const usize free_before = frames.free_frames();
    for (usize order = 0; order <= 4; ++order)
    {
        const usize count = usize{1} << order;
        auto head = memory.allocate_pages(1, order, order % 2 ? AllocationContext::atomic : AllocationContext::kernel);
        CHECK(head);
        const auto run = head.value();
        CHECK(run.address % (count * page) == 0);
        CHECK(zeroed(run.address, count * page));
        CHECK(memory.usage(1).pages == count && memory.usage(1).page_runs == 1);
        for (usize i = 0; i < count; ++i)
        {
            auto frame = frames.handle_at(run.index + i);
            CHECK(frame);
            const auto* descriptor = frames.descriptor(frame.value());
            CHECK(descriptor->kind == static_cast<u8>(PageKind::module_page));
            CHECK((descriptor->flags & module_page_order_mask) == order);
            CHECK(((descriptor->flags & module_page_head) != 0) == (i == 0));
            CHECK(descriptor->pins == 2 && descriptor->references == (i == 0 ? 1u : 0u));
            auto found = memory.page_of(run.address + i * page + 17);
            CHECK(found && found.value().index == run.index + i);
            auto head_of = memory.run_head(found.value());
            CHECK(head_of && head_of.value().index == run.index && head_of.value().generation == run.generation);
            if (i != 0)
            {
                CHECK(memory.put_pages(frame.value()).code() == StatusCode::invalid_argument);
            }
        }
        auto physical = memory.physical(run.address, count * page);
        CHECK(physical && physical.value() == run.address);
        auto back = memory.kernel_address(physical.value(), count * page);
        CHECK(back && back.value() == run.address);
        // A second owner's reference: the run lives until both drop, and the
        // allocating module is uncharged whoever drops last.
        CHECK(memory.get_pages(run));
        CHECK(memory.page_references(run).value() == 2);
        CHECK(memory.put_pages(run));
        CHECK(memory.usage(1).pages == count);
        CHECK(memory.put_pages(run));
        CHECK(memory.clean(1) && memory.usage(1).page_runs == 0);
        CHECK(memory.page_references(run).status().code() == StatusCode::invalid_argument);
        CHECK(memory.get_pages(run).code() == StatusCode::invalid_argument);
        CHECK(memory.put_pages(run).code() == StatusCode::invalid_argument);
        CHECK(memory.physical(run.address, 1).status().code() == StatusCode::fault); // Free frame.
    }
    CHECK(frames.free_frames() == free_before);
    CHECK(
        memory.allocate_pages(1, module_page_max_order + 1, AllocationContext::kernel).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(memory.allocate_pages(1, 0, AllocationContext::boot).status().code() == StatusCode::invalid_argument);
    // Half of the frames per module: 128 here.
    auto big = memory.allocate_pages(2, 7, AllocationContext::kernel);
    CHECK(big);
    CHECK(memory.allocate_pages(2, 0, AllocationContext::kernel).status().code() == StatusCode::no_memory);
    CHECK(memory.put_pages(big.value()));
    // Frames that are not module pages, and addresses outside managed RAM.
    auto plain = frames.allocate();
    CHECK(plain);
    CHECK(memory.page_of(plain.value().address).status().code() == StatusCode::not_found);
    CHECK(memory.run_head(plain.value()).status().code() == StatusCode::invalid_argument);
    CHECK(memory.get_pages(plain.value()).code() == StatusCode::invalid_argument);
    auto plain_physical = memory.physical(plain.value().address + 8, 16);
    CHECK(plain_physical && plain_physical.value() == plain.value().address + 8);
    CHECK(frames.release(plain.value()));
    CHECK(memory.physical(16, 64).status().code() == StatusCode::fault);
    CHECK(memory.physical(~uptr{0} - 8, 64).status().code() == StatusCode::invalid_argument);
    CHECK(memory.physical(plain.value().address, 0).status().code() == StatusCode::invalid_argument);
    CHECK(frames.free_frames() == free_before);
}

void direct_map()
{
    static_assert(direct_to_physical(0x1000, 0) == 0x1000);
    static_assert(direct_to_physical(0x80123000u, 0x80000000u) == 0x123000);
    static_assert(
        direct_to_physical(static_cast<uptr>(0xffffffff80123000ULL), static_cast<uptr>(0xffffffff80000000ULL))
        == 0x123000
    );
    // A MIPS-style offset over the model RAM: physical = address - offset.
    static Fixture fixture;
    ModuleMemory shifted;
    const uptr offset = 0x1000000;
    CHECK(shifted.bind(fixture.frames, &fixture.slab, offset));
    auto run = shifted.allocate_pages(0, 1, AllocationContext::kernel);
    CHECK(run);
    auto physical = shifted.physical(run.value().address, 2 * page);
    CHECK(physical && physical.value() == run.value().address - offset);
    auto back = shifted.kernel_address(physical.value(), 2 * page);
    CHECK(back && back.value() == run.value().address);
    CHECK(shifted.put_pages(run.value()));
}

void dma_plan()
{
    static_assert(dma_cache_operation(DmaDirection::to_device, DmaHandoff::to_device) == CacheOperation::writeback);
    static_assert(
        dma_cache_operation(DmaDirection::from_device, DmaHandoff::to_device) == CacheOperation::writeback_invalidate
    );
    static_assert(
        dma_cache_operation(DmaDirection::bidirectional, DmaHandoff::to_device) == CacheOperation::writeback_invalidate
    );
    static_assert(dma_cache_operation(DmaDirection::to_device, DmaHandoff::to_cpu) == CacheOperation::none);
    static_assert(dma_cache_operation(DmaDirection::from_device, DmaHandoff::to_cpu) == CacheOperation::invalidate);
    static_assert(dma_cache_operation(DmaDirection::bidirectional, DmaHandoff::to_cpu) == CacheOperation::invalidate);
    static_assert(
        !valid_dma_direction(static_cast<DmaDirection>(0)) && !valid_dma_direction(static_cast<DmaDirection>(4))
    );
}

void dma()
{
    static Fixture fixture;
    auto& memory = fixture.memory;
    auto run = memory.allocate_pages(0, 1, AllocationContext::kernel);
    CHECK(run);
    const uptr address = run.value().address;
    const u64 mask = ~u64{0};
    recorded.clear();
    barriers = 0;
    // Non-coherent: map writes back (and drops for a device write); the
    // handoff back to the CPU drops lines the device may have changed.
    auto bus = memory.dma_map<RecordingCache>(address, 2 * page, DmaDirection::to_device, mask);
    CHECK(bus && bus.value() == address);
    CHECK(
        recorded.size() == 1 && recorded[0].operation == CacheOperation::writeback && recorded[0].address == address
        && recorded[0].size == 2 * page
    );
    CHECK(memory.dma_unmap<RecordingCache>(bus.value(), 2 * page, DmaDirection::to_device));
    CHECK(recorded.size() == 1); // Nothing to drop for a device read.
    CHECK(memory.dma_map<RecordingCache>(address + 100, 1000, DmaDirection::from_device, mask));
    CHECK(
        recorded.size() == 2 && recorded[1].operation == CacheOperation::writeback_invalidate
        && recorded[1].address == address + 100 && recorded[1].size == 1000
    );
    CHECK(memory.dma_sync_for_cpu<RecordingCache>(address + 100, 1000, DmaDirection::from_device));
    CHECK(recorded.size() == 3 && recorded[2].operation == CacheOperation::invalidate);
    CHECK(memory.dma_sync_for_device<RecordingCache>(address, page, DmaDirection::bidirectional));
    CHECK(recorded.size() == 4 && recorded[3].operation == CacheOperation::writeback_invalidate);
    CHECK(memory.dma_unmap<RecordingCache>(address, page, DmaDirection::bidirectional));
    CHECK(recorded.size() == 5 && recorded[4].operation == CacheOperation::invalidate);
    CHECK(barriers == 6);
    // Coherent: barriers only.
    recorded.clear();
    CHECK(memory.dma_map<CoherentCache>(address, page, DmaDirection::bidirectional, mask));
    CHECK(memory.dma_sync_for_cpu<CoherentCache>(address, page, DmaDirection::bidirectional));
    CHECK(memory.dma_unmap<CoherentCache>(address, page, DmaDirection::from_device));
    CHECK(recorded.empty() && barriers == 9);
    // Refusals do no cache work.
    recorded.clear();
    CHECK(
        memory.dma_map<RecordingCache>(address, page, DmaDirection::to_device, address - 1).status().code()
        == StatusCode::unsupported
    );
    CHECK(
        memory.dma_map<RecordingCache>(address, page, DmaDirection::to_device, address + page - 2).status().code()
        == StatusCode::unsupported
    );
    CHECK(memory.dma_map<RecordingCache>(address, page, DmaDirection::to_device, address + page - 1));
    CHECK(
        memory.dma_map<RecordingCache>(address, page, static_cast<DmaDirection>(0), mask).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        memory.dma_sync_for_cpu<RecordingCache>(address, page, static_cast<DmaDirection>(7)).code()
        == StatusCode::invalid_argument
    );
    CHECK(memory.dma_map<RecordingCache>(16, 64, DmaDirection::to_device, mask).status().code() == StatusCode::fault);
    CHECK(memory.dma_unmap<RecordingCache>(16, 64, DmaDirection::to_device).code() == StatusCode::fault);
    CHECK(recorded.size() == 1);
    CHECK(memory.put_pages(run.value()));
    // The run is free now: neither mapping nor syncing reaches it.
    CHECK(
        memory.dma_map<RecordingCache>(address, page, DmaDirection::to_device, mask).status().code()
        == StatusCode::fault
    );
    CHECK(
        memory.dma_sync_for_device<RecordingCache>(address, page, DmaDirection::to_device).code() == StatusCode::fault
    );

    // Coherent buffers: an order-1 run for 5000 bytes, zeroed and written back
    // whole before the CPU uses its uncached alias.
    recorded.clear();
    auto buffer = memory.dma_allocate_coherent<RecordingCache>(2, 5000, mask);
    CHECK(buffer);
    CHECK(memory.usage(2).pages == 2 && memory.usage(2).page_runs == 1);
    CHECK(buffer.value().bus == buffer.value().head.address && buffer.value().size == 5000);
    CHECK(zeroed(reinterpret_cast<uptr>(buffer.value().cpu), 2 * page));
    CHECK(
        recorded.size() == 1 && recorded[0].operation == CacheOperation::writeback_invalidate
        && recorded[0].size == 2 * page
    );
    CHECK(memory.get_pages(buffer.value().head));
    CHECK(memory.dma_free_coherent<RecordingCache>(buffer.value()).code() == StatusCode::busy);
    CHECK(memory.put_pages(buffer.value().head));
    auto forged = buffer.value();
    forged.bus += page;
    CHECK(memory.dma_free_coherent<RecordingCache>(forged).code() == StatusCode::invalid_argument);
    forged = buffer.value();
    forged.cpu = static_cast<char*>(forged.cpu) + page;
    CHECK(memory.dma_free_coherent<RecordingCache>(forged).code() == StatusCode::invalid_argument);
    CHECK(memory.dma_free_coherent<RecordingCache>(buffer.value()));
    CHECK(memory.clean(2));
    CHECK(memory.dma_allocate_coherent<RecordingCache>(2, 0, mask).status().code() == StatusCode::invalid_argument);
    CHECK(
        memory.dma_allocate_coherent<RecordingCache>(2, (usize{page} << module_page_max_order) + 1, mask)
            .status()
            .code()
        == StatusCode::invalid_argument
    );
    // The next-fit hint now points above the only eligible page.
    auto low = memory.allocate_pages(2, 0, AllocationContext::kernel);
    CHECK(low);
    const auto ceiling = low.value().address + page - 1;
    CHECK(memory.put_pages(low.value()));
    auto bounded = memory.dma_allocate_coherent<RecordingCache>(2, page, ceiling);
    CHECK(bounded && bounded.value().bus <= ceiling - (page - 1));
    CHECK(memory.dma_free_coherent<RecordingCache>(bounded.value()));
    CHECK(memory.dma_allocate_coherent<RecordingCache>(2, page, 0xfff).status().code() == StatusCode::unsupported);
    CHECK(memory.clean(2)); // The refused buffer's run went back.
}

template <arch::Architecture A>
void profile_policy(bool coherent)
{
    using Traits = arch::DmaTraits<A>;
    using Cache = arch::DmaCache<A>;
    static_assert(DmaCachePolicy<Cache>);
    CHECK(Traits::coherent == coherent && Cache::coherent == coherent);
    if (coherent)
    {
        CHECK(Cache::uncached_alias(0x12345000).value() == 0x12345000);
        CHECK(Cache::cached_alias(0x12345000).value() == 0x12345000);
        return;
    }
    const u64 base = Traits::cached_window;
    CHECK(Traits::window_size == 0x20000000 && Traits::uncached_offset == 0x20000000);
    if constexpr (sizeof(uptr) == 8 || A == arch::Architecture::mips)
    {
        const auto inside = static_cast<uptr>(base + 0x123000);
        CHECK(Cache::uncached_alias(inside).value() == static_cast<uptr>(base + 0x20123000));
        CHECK(Cache::cached_alias(static_cast<uptr>(base + 0x20123000)).value() == inside);
        CHECK(Cache::uncached_alias(static_cast<uptr>(base + 0x20000000)).status().code() == StatusCode::unsupported);
        CHECK(Cache::uncached_alias(static_cast<uptr>(base - 0x1000)).status().code() == StatusCode::unsupported);
        CHECK(Cache::cached_alias(inside).status().code() == StatusCode::invalid_argument);
    }
}

void profiles()
{
    using arch::Architecture;
    profile_policy<Architecture::i386>(true);
    profile_policy<Architecture::x86_64>(true);
    profile_policy<Architecture::aarch64>(true);
    profile_policy<Architecture::arm32>(true);
    profile_policy<Architecture::rv64>(true);
    profile_policy<Architecture::rv32>(true);
    profile_policy<Architecture::loongarch64>(true);
    profile_policy<Architecture::mips>(false);
    profile_policy<Architecture::mips64>(false);
    profile_policy<Architecture::ppc>(true);
    static_assert(arch::DmaTraits<Architecture::mips>::cached_window == 0x80000000ULL);
    static_assert(arch::DmaTraits<Architecture::mips64>::cached_window == 0xffffffff80000000ULL);
    // Hosted builds run no cache instruction.
    CHECK(arch::dma_maintain(CacheOperation::writeback, 0x1000, 64) == 0);
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Four CPUs share one run's references while each allocates, writes and
// drops runs and heap objects of its own module slot. The shared run is
// freed exactly once, by whichever CPU drops the last reference, and every
// account returns to zero.
void concurrent()
{
    static Fixture fixture;
    auto& memory = fixture.memory;
    const usize free_before = fixture.free_with_slab();
    auto shared = memory.allocate_pages(0, 2, AllocationContext::kernel);
    CHECK(shared);
    for (int i = 0; i < 4 * 1000; ++i)
    {
        CHECK(memory.get_pages(shared.value()));
    }
    CHECK(memory.open(3) && memory.open(4));
    std::atomic<u64> failures{0};
    test::race(
        4,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 977u};
            const usize slot = cpu;
            for (int round = 0; round < 1000; ++round)
            {
                if (!memory.put_pages(shared.value()))
                {
                    ++failures;
                }
                auto run = memory.allocate_pages(slot, random.next() % 3, AllocationContext::kernel);
                if (run)
                {
                    *reinterpret_cast<volatile unsigned*>(run.value().address) = cpu;
                    if (*reinterpret_cast<volatile unsigned*>(run.value().address) != cpu
                        || !memory.put_pages(run.value()))
                    {
                        ++failures;
                    }
                }
                const usize size = 16u << (random.next() % 8);
                auto object = memory.allocate(slot, size, AllocationContext::kernel);
                if (object && !memory.free(slot, object.value(), size))
                {
                    ++failures;
                }
            }
        }
    );
    CHECK(failures.load() == 0);
    CHECK(memory.page_references(shared.value()).value() == 1);
    CHECK(memory.put_pages(shared.value()));
    for (usize slot = 0; slot <= 4; ++slot)
    {
        CHECK(memory.clean(slot));
    }
    CHECK(fixture.free_with_slab() == free_before);
    CHECK(test::lock_violations() == 0);
}
#endif

} // namespace

int main()
{
    binding();
    heap();
    heap_limit();
    pages();
    direct_map();
    dma_plan();
    dma();
    profiles();
#if defined(OK_HOSTED_LOCK_MODEL)
    concurrent();
    std::puts("module memory race model: pass");
#endif
    std::puts("module memory model: pass");
    return 0;
}

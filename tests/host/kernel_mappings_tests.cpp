// Kernel virtual mappings for native modules (ok/memory/kernel_mappings.hpp,
// GPU plan K1 row 3) over host-backed RAM with recording backends, plus the
// per-profile mapping table of ok/arch/kernel_mappings.hpp for all ten
// profiles. scope=model: window "entries" are recorded, never translated,
// and the other CPUs' flushes are simulated acknowledgements; the in-guest
// module-mappings test point is the execution check.

#include "ok/arch/kernel_mappings.hpp"
#include "ok/memory/kernel_mappings.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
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

struct Fixture
{
    alignas(page * 16) std::array<std::byte, ram_pages * page> ram{};
    FrameMetadataStorage<ram_pages> metadata;
    FrameAllocator frames;
    SlabAllocator slab;
    ModuleMemory memory;
    KernelMappings mappings;

    Fixture()
    {
        const MemoryRegion region{reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable};
        CHECK(frames.initialize({&region, 1}, page, metadata.bytes));
        CHECK(slab.initialize(frames, 32, 0));
        CHECK(memory.bind(frames, &slab, 0));
        CHECK(mappings.bind(memory));
        for (usize slot = 0; slot < 5; ++slot)
        {
            CHECK(memory.open(slot) && mappings.open(slot));
        }
    }

    [[nodiscard]] u64 ram_end() const
    {
        return reinterpret_cast<uptr>(ram.data()) + ram.size();
    }
};

// A window backend that records entries per window page. The "other CPUs"
// acknowledge a shootdown when the test says so, or after `ack_after_kicks`
// kicks.
constexpr uptr window_base = 0x7f0000000000ULL;
constexpr usize window_pages = 64;

struct WindowEntry
{
    std::atomic<u64> physical{0};
    std::atomic<u8> attribute{0};
    std::atomic<bool> present{false};
    std::atomic<u32> owner{0}; // Race model: the CPU that installed it.
};

struct WindowModel
{
    using Entry = WindowEntry;
    static inline std::array<Entry, window_pages> entries{};
    static inline std::atomic<u64> generation{0};
    static inline std::atomic<u64> acknowledged{0};
    static inline std::atomic<u64> local_flushes{0};
    static inline std::atomic<u64> kicks{0};
    static inline std::atomic<u64> clock{0};
    static inline std::atomic<u64> prepares{0};
    static inline std::atomic<bool> auto_ack{true};
    static inline std::atomic<u64> ack_after_kicks{0};

    static constexpr bool window = true;

    static MappingAttribute grant(MappingAttribute requested, MappingKind)
    {
        return requested;
    }

    static Result<KernelWindow> prepare()
    {
        prepares.fetch_add(1);
        return KernelWindow{window_base, window_pages};
    }

    static Entry& at(uptr va)
    {
        CHECK(va >= window_base && va < window_base + window_pages * page && va % page == 0);
        return entries[(va - window_base) / page];
    }

    static void install(uptr va, u64 pa, MappingAttribute attribute)
    {
        auto& entry = at(va);
        CHECK(!entry.present.load()); // Never over a live entry.
        entry.physical.store(pa);
        entry.attribute.store(static_cast<u8>(attribute));
        entry.owner.store(smp::current_cpu());
        entry.present.store(true);
    }

    static void clear(uptr va)
    {
        auto& entry = at(va);
        CHECK(entry.present.load());
        entry.present.store(false);
    }

    static void flush_local(uptr, usize)
    {
        local_flushes.fetch_add(1);
    }

    static u64 shootdown()
    {
        const u64 value = generation.fetch_add(1) + 1;
        if (auto_ack.load())
        {
            acknowledged.store(value);
        }
        return value;
    }

    static bool flushed(u64 value)
    {
        return acknowledged.load() >= value;
    }

    static void kick(u64 value)
    {
        const u64 count = kicks.fetch_add(1) + 1;
        if (ack_after_kicks.load() != 0 && count >= ack_after_kicks.load())
        {
            acknowledged.store(value > acknowledged.load() ? value : acknowledged.load());
        }
    }

    static u64 now_ns()
    {
        return clock.fetch_add(1000) + 1000;
    }

    static Result<uptr> direct(u64, usize, MappingAttribute, MappingKind)
    {
        return Status::unsupported("window model");
    }
};

static_assert(KernelMappingBackend<WindowModel>);

// A direct backend: an alias offset for pages, another for devices, and a
// limit above which nothing reaches.
constexpr uptr device_alias = 0x100000000000ULL;

struct DirectModel
{
    static constexpr bool window = false;

    static MappingAttribute grant(MappingAttribute requested, MappingKind kind)
    {
        return kind == MappingKind::device || requested != MappingAttribute::cached ? MappingAttribute::uncached
                                                                                    : MappingAttribute::cached;
    }

    static Result<KernelWindow> prepare()
    {
        return Status::unsupported("direct model");
    }

    static void install(uptr, u64, MappingAttribute)
    {
        CHECK(false);
    }

    static void clear(uptr)
    {
        CHECK(false);
    }

    static void flush_local(uptr, usize)
    {
        CHECK(false);
    }

    static u64 shootdown()
    {
        return 1;
    }

    static bool flushed(u64)
    {
        return true;
    }

    static void kick(u64)
    {
    }

    static u64 now_ns()
    {
        return 0;
    }

    static Result<uptr> direct(u64 pa, usize pages, MappingAttribute attribute, MappingKind kind)
    {
        if (pa + pages * page > 0x0100000000000000ULL)
        {
            return Status::unsupported("beyond the direct reach");
        }
        if (kind == MappingKind::device || attribute != MappingAttribute::cached)
        {
            return static_cast<uptr>(pa + device_alias);
        }
        return static_cast<uptr>(pa);
    }
};

static_assert(KernelMappingBackend<DirectModel>);

void reset_window_model()
{
    for (auto& entry : WindowModel::entries)
    {
        entry.present.store(false);
    }
    WindowModel::generation = 0;
    WindowModel::acknowledged = 0;
    WindowModel::auto_ack = true;
    WindowModel::ack_after_kicks = 0;
}

std::array<PhysicalFrame, 3> scattered_pages(Fixture& fixture, usize slot)
{
    std::array<PhysicalFrame, 3> runs{};
    for (auto& run : runs)
    {
        auto allocated = fixture.memory.allocate_pages(slot, 0, AllocationContext::kernel);
        CHECK(allocated);
        run = allocated.value();
    }
    return runs;
}

void window_vmap()
{
    reset_window_model();
    Fixture fixture;
    auto& mappings = fixture.mappings;
    auto runs = scattered_pages(fixture, 0);
    const PhysicalFrame array[2] = {runs[2], runs[0]};
    CHECK(!mappings.state().prepared);
    auto mapped = mappings.map_pages<WindowModel>(0, array, MappingAttribute::write_combining);
    CHECK(mapped);
    CHECK(mappings.state().prepared && WindowModel::prepares.load() == 1);
    const auto& mapping = mapped.value();
    CHECK(mapping.address == window_base && mapping.size == 2 * page && mapping.kind == MappingKind::pages);
    CHECK(mapping.granted == MappingAttribute::write_combining && mapping.generation != 0);
    // In order, with the guard page after them left unmapped.
    CHECK(WindowModel::at(window_base).physical == runs[2].address);
    CHECK(WindowModel::at(window_base + page).physical == runs[0].address);
    CHECK(WindowModel::at(window_base).attribute == static_cast<u8>(MappingAttribute::write_combining));
    CHECK(!WindowModel::at(window_base + 2 * page).present);
    // The next mapping starts after the guard page.
    const PhysicalFrame one[1] = {runs[1]};
    auto next = mappings.map_pages<WindowModel>(1, one, MappingAttribute::cached);
    CHECK(next && next.value().address == window_base + 3 * page);
    CHECK(mappings.usage(0).mappings == 1 && mappings.usage(0).pages == 2 && mappings.usage(1).mappings == 1);
    CHECK(!mappings.clean(0) && mappings.open(0).code() == StatusCode::busy);
    const auto state = mappings.state();
    CHECK(state.live == 2 && state.retiring == 0 && state.used_pages == 5);

    // Refusals change nothing.
    CHECK(
        mappings.map_pages<WindowModel>(0, std::span<const PhysicalFrame>{}, MappingAttribute::cached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_pages<WindowModel>(0, array, static_cast<MappingAttribute>(9)).status().code()
        == StatusCode::invalid_argument
    );
    const PhysicalFrame misaligned[1] = {{runs[1].address + 4, runs[1].index, runs[1].owner, 0}};
    CHECK(
        mappings.map_pages<WindowModel>(0, misaligned, MappingAttribute::cached).status().code()
        == StatusCode::invalid_argument
    );
    const PhysicalFrame outside[1] = {{static_cast<uptr>(fixture.ram_end() + page), 0, nullptr, 0}};
    CHECK(mappings.map_pages<WindowModel>(0, outside, MappingAttribute::cached).status().code() == StatusCode::fault);
    CHECK(
        mappings.map_pages<WindowModel>(kernel_memory_slot + 1, one, MappingAttribute::cached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(mappings.state().live == 2);

    // Unmap: another slot, a forged generation and a wrong address are refused.
    CHECK(mappings.unmap<WindowModel>(1, mapping).code() == StatusCode::invalid_argument);
    KernelMapping forged = mapping;
    ++forged.generation;
    CHECK(mappings.unmap<WindowModel>(0, forged).code() == StatusCode::invalid_argument);
    forged = mapping;
    forged.address += page;
    CHECK(mappings.unmap<WindowModel>(0, forged).code() == StatusCode::invalid_argument);
    const auto flushes = WindowModel::local_flushes.load();
    CHECK(mappings.unmap<WindowModel>(0, mapping));
    CHECK(!WindowModel::at(window_base).present && !WindowModel::at(window_base + page).present);
    CHECK(WindowModel::local_flushes.load() == flushes + 1);
    CHECK(mappings.unmap<WindowModel>(0, mapping).code() == StatusCode::invalid_argument);
    CHECK(mappings.clean(0) && mappings.state().retiring == 0 && mappings.state().shootdowns == 1);
    CHECK(mappings.unmap<WindowModel>(1, next.value()));
    CHECK(mappings.state().used_pages == 0 && mappings.state().live == 0);
    // The kernel has a slot of its own behind those of the modules.
    auto own = mappings.map_pages<WindowModel>(kernel_memory_slot, one, MappingAttribute::cached);
    CHECK(own && mappings.usage(kernel_memory_slot).mappings == 1 && !mappings.clean(kernel_memory_slot));
    CHECK(mappings.unmap<WindowModel>(kernel_memory_slot, own.value()) && mappings.clean(kernel_memory_slot));
    for (auto& run : runs)
    {
        CHECK(fixture.memory.put_pages(run));
    }
}

// A retiring range is not reused before every CPU flushed it.
void window_shootdown()
{
    reset_window_model();
    Fixture fixture;
    auto& mappings = fixture.mappings;
    auto run = fixture.memory.allocate_pages(0, 5, AllocationContext::kernel); // 32 pages
    CHECK(run);
    std::array<PhysicalFrame, 31> array{};
    for (usize i = 0; i < array.size(); ++i)
    {
        array[i] = {run.value().address + i * page, run.value().index + i, run.value().owner, 0};
    }
    auto first = mappings.map_pages<WindowModel>(0, array, MappingAttribute::cached);  // 32 window pages
    auto second = mappings.map_pages<WindowModel>(0, array, MappingAttribute::cached); // 64
    CHECK(first && second && mappings.state().used_pages == 64);
    WindowModel::auto_ack = false;
    CHECK(mappings.unmap<WindowModel>(0, first.value()));
    auto state = mappings.state();
    CHECK(state.retiring == 1 && state.live == 1 && state.used_pages == 64);
    // No room until the other CPUs flush.
    CHECK(mappings.map_pages<WindowModel>(0, array, MappingAttribute::cached).status().code() == StatusCode::overflow);
    CHECK(mappings.purge<WindowModel>(false));
    CHECK(mappings.state().retiring == 1);
    // A wait that never sees the flush times out (the model clock runs fast).
    CHECK(mappings.purge<WindowModel>(true).code() == StatusCode::busy);
    CHECK(WindowModel::kicks.load() > 0);
    // A wait whose kicks get the flush done frees the range.
    WindowModel::ack_after_kicks = WindowModel::kicks.load() + 3;
    CHECK(mappings.purge<WindowModel>(true));
    CHECK(mappings.state().retiring == 0 && mappings.state().used_pages == 32);
    auto third = mappings.map_pages<WindowModel>(0, array, MappingAttribute::uncached);
    CHECK(third && third.value().address == window_base);
    WindowModel::auto_ack = true;
    CHECK(mappings.unmap<WindowModel>(0, second.value()) && mappings.unmap<WindowModel>(0, third.value()));
    CHECK(mappings.state().used_pages == 0);
    CHECK(fixture.memory.put_pages(run.value()));
}

void window_device()
{
    reset_window_model();
    Fixture fixture;
    auto& mappings = fixture.mappings;
    const u64 device = 0xfe0004507ULL; // Beyond 32 bits, mid-page.
    auto uc = mappings.map_device<WindowModel>(2, device, 8, MappingAttribute::uncached);
    CHECK(uc && uc.value().kind == MappingKind::device && uc.value().size == 8);
    CHECK(uc.value().address == window_base + 0x507);
    CHECK(WindowModel::at(window_base).physical == 0xfe0004000ULL);
    // Two pages when the range crosses a page boundary.
    auto wc = mappings.map_device<WindowModel>(2, 0xfe0004ff0ULL, 0x20, MappingAttribute::write_combining);
    CHECK(wc && wc.value().address == window_base + 2 * page + 0xff0);
    CHECK(WindowModel::at(window_base + 3 * page).physical == 0xfe0005000ULL);
    CHECK(!WindowModel::at(window_base + 4 * page).present);
    // RAM, empty, wrapping and cached device ranges are refused.
    const u64 ram = reinterpret_cast<uptr>(fixture.ram.data());
    CHECK(
        mappings.map_device<WindowModel>(2, ram + 3 * page, 16, MappingAttribute::uncached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_device<WindowModel>(2, ram - 16, 32, MappingAttribute::uncached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_device<WindowModel>(2, device, 0, MappingAttribute::uncached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_device<WindowModel>(2, ~u64{0} - 8, 64, MappingAttribute::uncached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_device<WindowModel>(2, device, 8, MappingAttribute::cached).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        mappings.map_device<WindowModel>(2, device, window_pages * page, MappingAttribute::uncached).status().code()
        == StatusCode::overflow
    );
    CHECK(mappings.usage(2).mappings == 2 && mappings.usage(2).pages == 3);
    CHECK(mappings.unmap<WindowModel>(2, uc.value()) && mappings.unmap<WindowModel>(2, wc.value()));
    CHECK(mappings.clean(2) && mappings.state().used_pages == 0);
}

void direct_profile()
{
    Fixture fixture;
    auto& mappings = fixture.mappings;
    auto runs = scattered_pages(fixture, 3);
    const PhysicalFrame scattered[2] = {runs[2], runs[0]};
    CHECK(
        mappings.map_pages<DirectModel>(3, scattered, MappingAttribute::cached).status().code()
        == StatusCode::unsupported
    );
    auto pair = fixture.memory.allocate_pages(3, 1, AllocationContext::kernel);
    CHECK(pair);
    const PhysicalFrame contiguous[2] = {
        pair.value(),
        {pair.value().address + page, pair.value().index + 1, pair.value().owner, 0}
    };
    auto cached = mappings.map_pages<DirectModel>(3, contiguous, MappingAttribute::cached);
    CHECK(
        cached && cached.value().address == pair.value().address && cached.value().granted == MappingAttribute::cached
    );
    auto combining = mappings.map_pages<DirectModel>(3, contiguous, MappingAttribute::write_combining);
    CHECK(combining && combining.value().address == pair.value().address + device_alias);
    CHECK(combining.value().granted == MappingAttribute::uncached);
    auto device = mappings.map_device<DirectModel>(3, 0x10001004ULL, 4, MappingAttribute::write_combining);
    CHECK(
        device && device.value().address == 0x10001004ULL + device_alias
        && device.value().granted == MappingAttribute::uncached
    );
    CHECK(
        mappings.map_device<DirectModel>(3, 0x0100000000000000ULL, 4, MappingAttribute::uncached).status().code()
        == StatusCode::unsupported
    );
    CHECK(mappings.usage(3).mappings == 3 && !mappings.clean(3));
    CHECK(mappings.state().used_pages == 0);
    CHECK(mappings.unmap<DirectModel>(4, device.value()).code() == StatusCode::invalid_argument);
    CHECK(
        mappings.unmap<DirectModel>(3, device.value()) && mappings.unmap<DirectModel>(3, cached.value())
        && mappings.unmap<DirectModel>(3, combining.value())
    );
    CHECK(mappings.unmap<DirectModel>(3, cached.value()).code() == StatusCode::invalid_argument);
    CHECK(mappings.clean(3) && mappings.state().live == 0);
    for (auto& run : runs)
    {
        CHECK(fixture.memory.put_pages(run));
    }
    CHECK(fixture.memory.put_pages(pair.value()));
}

void records_exhaust()
{
    Fixture fixture;
    auto& mappings = fixture.mappings;
    std::array<KernelMapping, kernel_mapping_records> all{};
    for (auto& mapping : all)
    {
        auto mapped = mappings.map_device<DirectModel>(4, 0x20000000ULL, 4, MappingAttribute::uncached);
        CHECK(mapped);
        mapping = mapped.value();
    }
    CHECK(
        mappings.map_device<DirectModel>(4, 0x20000000ULL, 4, MappingAttribute::uncached).status().code()
        == StatusCode::overflow
    );
    for (auto& mapping : all)
    {
        CHECK(mappings.unmap<DirectModel>(4, mapping));
    }
    CHECK(mappings.clean(4));
}

// The documented table (ok/arch/kernel_mappings.hpp) for all ten profiles.
template <arch::Architecture A>
void profile(
    bool window,
    uptr base,
    MappingAttribute wc_pages,
    MappingAttribute wc_device,
    MappingAttribute uc_pages,
    MappingAttribute cached_pages,
    bool ipi
)
{
    using T = arch::KernelMappingTraits<A>;
    CHECK(T::window == window && T::window_base == base && (T::window_pages != 0) == window);
    CHECK(T::grant(MappingAttribute::write_combining, MappingKind::pages) == wc_pages);
    CHECK(T::grant(MappingAttribute::write_combining, MappingKind::device) == wc_device);
    CHECK(T::grant(MappingAttribute::uncached, MappingKind::pages) == uc_pages);
    CHECK(T::grant(MappingAttribute::uncached, MappingKind::device) == MappingAttribute::uncached);
    CHECK(T::grant(MappingAttribute::cached, MappingKind::pages) == cached_pages);
    CHECK(T::ipi_shootdown == ipi);
}

void profiles()
{
    using arch::Architecture;
    constexpr auto c = MappingAttribute::cached, w = MappingAttribute::write_combining, u = MappingAttribute::uncached;
    profile<Architecture::x86_64>(true, 0xffffffffd0000000ULL, w, w, u, c, true);
    profile<Architecture::aarch64>(true, 0x80000000, w, w, u, c, false);
    profile<Architecture::ppc>(true, 0x80000000, w, w, u, c, false);
    profile<Architecture::i386>(false, 0, c, u, c, c, false);
    profile<Architecture::arm32>(false, 0, u, u, u, u, false);
    profile<Architecture::rv64>(false, 0, c, u, c, c, false);
    profile<Architecture::rv32>(false, 0, c, u, c, c, false);
    profile<Architecture::loongarch64>(false, 0, u, u, u, u, false);
    profile<Architecture::mips>(false, 0, u, u, u, c, false);
    profile<Architecture::mips64>(false, 0, u, u, u, c, false);
    static_assert(arch::KernelMappingTraits<Architecture::x86_64>::window_pages == kernel_window_max_pages);
    static_assert(arch::KernelMappingTraits<Architecture::mips>::kseg1 == 0xa0000000ULL);
    static_assert(arch::KernelMappingTraits<Architecture::mips64>::kseg1 == 0xffffffffa0000000ULL);
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Four CPUs map and unmap window ranges of their own slots at once; no page
// is ever handed to two mappings (install refuses a live entry) and the
// window and the records return to empty.
void concurrent()
{
    reset_window_model();
    static Fixture fixture;
    auto& mappings = fixture.mappings;
    auto run = fixture.memory.allocate_pages(0, 3, AllocationContext::kernel);
    CHECK(run);
    std::array<PhysicalFrame, 8> array{};
    for (usize i = 0; i < array.size(); ++i)
    {
        array[i] = {run.value().address + i * page, run.value().index + i, run.value().owner, 0};
    }
    std::atomic<u64> failures{0}, mapped{0};
    test::race(
        4,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 131u};
            for (int round = 0; round < 2000; ++round)
            {
                const usize count = 1 + random.next() % 6;
                auto mapping = mappings.map_pages<WindowModel>(cpu, {array.data(), count}, MappingAttribute::cached);
                if (!mapping)
                {
                    if (mapping.status().code() != StatusCode::overflow)
                    {
                        ++failures;
                    }
                    continue;
                }
                ++mapped;
                for (usize i = 0; i < count; ++i)
                {
                    if (WindowModel::at(mapping.value().address + i * page).owner.load() != cpu)
                    {
                        ++failures;
                    }
                }
                if (!mappings.unmap<WindowModel>(cpu, mapping.value()))
                {
                    ++failures;
                }
            }
        }
    );
    CHECK(failures.load() == 0 && mapped.load() > 1000);
    CHECK(mappings.purge<WindowModel>(true));
    const auto state = mappings.state();
    CHECK(state.live == 0 && state.retiring == 0 && state.used_pages == 0);
    for (unsigned cpu = 1; cpu <= 4; ++cpu)
    {
        CHECK(mappings.clean(cpu));
    }
    CHECK(fixture.memory.put_pages(run.value()));
    CHECK(test::lock_violations() == 0);
}
#endif

} // namespace

int main()
{
    window_vmap();
    window_shootdown();
    window_device();
    direct_profile();
    records_exhaust();
    profiles();
#if defined(OK_HOSTED_LOCK_MODEL)
    concurrent();
    std::puts("kernel mappings race model: pass");
#else
    std::puts("kernel mappings model: pass");
#endif
    return 0;
}

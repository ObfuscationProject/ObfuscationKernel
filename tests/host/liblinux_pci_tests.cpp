#include "arch/x86_64/domain_memory.hpp"
#include "domain/function.hpp"
#include "domain/memory.hpp"

#include <algorithm>
#include <cassert>
#include <csetjmp>
#include <cstring>
#include <memory>
#include <optional>

// A request names only the fields that it uses.
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

using namespace ok;
using namespace ok::domain;

namespace
{
#include "pci.inc"

constexpr usize ram_pages = PciStorage::shared_pages + PciStorage::file_pages + 32 + 256 + 64;
alignas(LL_PAGE) u8 ram[ram_pages * LL_PAGE];
alignas(8) std::byte metadata[memory::FrameAllocator::metadata_bytes_for(ram_pages, 1)];

constexpr u64 registers = 0xfe000000;

// A function with configuration space, two BARs and the registers of QEMU's teaching device.
struct Model
{
    using Pages = Window<x86::leaf, 3>;

    domain::Memory<PciStorage>* memory{};
    PciStorage* storage{};
    Pages pages{};
    std::array<u32, 1024> space{};
    std::array<u8, 4096> buffer{};
    u64 source{}, target{}, count{}, now{1}, claimed{};
    u32 live{}, reasons{}, lines{}, pending{}, writes{}, resets{}, fences{};
    PciInterrupt kind{};
    bool messages{true}, mastering{}, masked{}, reject{}, edu{true}, orderly{}, unknown{};
    Fence result{Fence::drained};

    Model()
    {
        space[0] = 0x11e81234;
        space[1] = 0x00100002;
        space[4] = static_cast<u32>(registers);
        // MSI at 0x40, power at 0x60, MSI-X at 0x70 with its table in BAR 0, PCI Express at 0x80, virtual functions.
        space[0x40 / 4] = 0x00000005;
        space[0x70 / 4] = 0x00040011;
        space[0x74 / 4] = 0x3000;
        space[0x78 / 4] = 0x5010;
        space[0x88 / 4] = 0x00012810;
        space[0x140 / 4] = 0x10;
    }

    bool publish(PciStorage& s)
    {
        assert(!storage);
        storage = &s;
        pages.initialize(s.tables);
        return map_domain(
            s,
            [&](uptr va, const void* base, usize size, Access access)
            { return va < Pages::base || pages.map(va, reinterpret_cast<uptr>(base), size / LL_PAGE, access); }
        );
    }

    bool claim(u64 generation)
    {
        claimed = generation;
        return !reject;
    }

    Result<PciBar> bar(u8 index) const
    {
        if (index == 0)
        {
            return PciBar{.bus = registers, .physical = registers, .size = 0x100000};
        }
        if (index == 2)
        {
            return PciBar{.bus = 0xe0000800, .physical = 0xe0000800, .size = 0x800, .wide = true, .prefetch = true};
        }
        if (index == 4)
        {
            return PciBar{.bus = 0xc000, .physical = 0xc000, .size = 32, .io = true};
        }
        return Status::not_found("no BAR");
    }

    u32 read(u16 offset) const
    {
        return space[offset / 4];
    }

    void write(u16 offset, u32 value)
    {
        ++writes;
        space[offset / 4] = value;
    }

    Result<u16> capability(u16 id, bool extended) const
    {
        if (unknown)
        {
            return Status::busy("somebody else uses the service");
        }
        const auto place = [&]() -> u32
        {
            if (extended)
            {
                return id == 0x10 ? 0x140 : 0;
            }
            return edu          ? 0
                   : id == 1    ? 0x60
                   : id == 5    ? 0x40
                   : id == 0x11 ? 0x70
                   : id == 0x10 ? 0x80
                   : id == 0x13 ? 0xe0
                                : 0;
        };
        return static_cast<u16>(place());
    }

    bool map(uptr va, u64 address, usize count, Access access)
    {
        // As the CPU does with every table on the way to a page that the driver used.
        for (auto& entry : storage->tables[0].entries)
        {
            entry |= entry ? 0x20 : 0;
        }
        return pages.map(va, address, count, access);
    }

    void unmap(uptr va, usize count)
    {
        pages.unmap(va, count);
    }

    u8* allocate(usize count, u64 last)
    {
        return memory->take(count, last);
    }

    void release(const u8* bytes, usize)
    {
        memory->give(bytes);
    }

    Status vectors(PciInterrupt wanted, u32 n)
    {
        if (n && (wanted == PciInterrupt::msix || (wanted == PciInterrupt::msi && !messages)))
        {
            return Status::unsupported("no such vectors");
        }
        lines = n;
        kind = wanted;
        masked = false;
        return {};
    }

    Status mask(u32 index, bool on)
    {
        assert(index < lines);
        masked = on;
        return {};
    }

    Status master(bool on)
    {
        mastering = on;
        return {};
    }

    Status reset()
    {
        ++resets;
        return Status::unsupported("no FLR");
    }

    u64 frequency() const
    {
        return 1000000000;
    }

    u64 clock() const
    {
        return now;
    }

    Fence fence(bool stopped)
    {
        ++fences;
        orderly = stopped;
        lines = 0;
        mastering = false;
        return result;
    }

    bool retire()
    {
        storage = nullptr;
        return true;
    }

    // The device's side.
    void raise(u32 bits)
    {
        reasons |= bits;
        if (reasons && lines && !masked)
        {
            masked = kind == PciInterrupt::intx;
            pending = 1;
        }
    }

    void* memory_at(u64 bus) const
    {
        assert(mastering && bus >= reinterpret_cast<uptr>(ram) && bus < reinterpret_cast<uptr>(ram) + sizeof(ram));
        return reinterpret_cast<void*>(static_cast<uptr>(bus));
    }
};

static_assert(PciBoard<Model, PciStorage>);

struct Bench
{
    memory::FrameAllocator frames;
    std::optional<domain::Memory<PciStorage>> memory{};
    Supervisor owner{};
    Port port{};
    Model model{};
    std::optional<PciFunction<Model>> service{};
    Policy policy{Authority::exact, sha256(fixture), sha256(manifest)};
    std::array<u8, sizeof(manifest)> description = std::to_array(manifest);
    PciPackage package{};
    u64 now{1}, sequence{};

    Bench()
    {
        std::memset(ram, 0xee, sizeof(ram));
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
        assert(frames.initialize({&region, 1}, LL_PAGE, metadata));
        assert(!std::memcmp(approved_image, policy.image.data(), 32));
        assert(!std::memcmp(approved_manifest, policy.manifest.data(), 32));
        const auto described = describe_pci(description, policy, LL_X86_64);
        assert(described);
        package = described.value();
        memory.emplace(frames, package.heap_pages);
        assert(memory->storage() && memory->storage()->heap_pages() == 32);
    }

    PciFunction<Model>& start(u32 scenario = 0, u32 profile = LL_PCI)
    {
        model.memory = &*memory;
        package.profile = profile;
        sequence = 0;
        auto& worker = service.emplace(owner, *memory->storage(), model, port);
        assert(worker.start(fixture, policy, package, LL_X86_64, scenario) || model.reject);
        worker.resume(now, false);
        return worker;
    }

    // One request from a driver that this test plays itself.
    std::optional<ll_message> call(ll_message r)
    {
        auto& wire = memory->storage()->wire;
        r.size = sizeof(r);
        r.generation = service->generation();
        r.sequence = ++sequence;
        r.handle = wire.header.device;
        assert(ll_put(&wire.commands, &r) == 1);
        service->trap(Exit::call);
        ll_message reply;
        if (!service->live() || ll_get(&wire.replies, &reply) != 1)
        {
            return {};
        }
        return reply;
    }

    u32 status(ll_message r)
    {
        const auto reply = call(r);
        assert(reply);
        return reply->status;
    }

    ll_message event()
    {
        ll_message event;
        assert(ll_get(&memory->storage()->wire.events, &event) == 1);
        return event;
    }

    bool wait(u64 completed = 0)
    {
        return call({.operation = LL_ARM, .value = 5}) && call({.operation = LL_WAIT, .value = completed})
               && service->waiting();
    }
};

Bench* bench;
std::jmp_buf ended;
extern "C" void ll_pci_entry();

extern "C" ll_exchange* ll_pci_wire()
{
    return &bench->memory->storage()->wire;
}

extern "C" ll_net* ll_pci_net()
{
    return &bench->memory->storage()->region;
}

extern "C" void ll_pci_enter()
{
    auto& worker = *bench->service;
    worker.trap(Exit::call);
    if (worker.waiting())
    {
        auto& model = bench->model;
        worker.interrupt(model.pending);
        model.pending = 0;
        // Without an interrupt only the deadline ends the wait.
        worker.resume(bench->now += LL_TICK_NS, false);
        if (worker.waiting())
        {
            worker.resume(bench->now += 60ull * LL_TICK_NS, false);
        }
    }
    if (!worker.live())
    {
        std::longjmp(ended, 1);
    }
}

// The bus or RAM address behind an address of the domain.
u64 behind(u64 address, u64 access)
{
    const u64 leaf = bench->model.pages.lookup(static_cast<uptr>(address));
    assert(leaf && (leaf & ~x86::address_mask & ~x86::nx) == access);
    return (leaf & x86::address_mask) + (address & (LL_PAGE - 1));
}

extern "C" void* ll_pci_memory(ll_u64 address)
{
    if (address == LL_PCI_RUNS_BASE)
    {
        return bench->memory->storage()->bus;
    }
    return reinterpret_cast<void*>(static_cast<uptr>(behind(address, 3)));
}

extern "C" ll_u64 ll_pci_read(ll_u64 address, unsigned width)
{
    auto& m = bench->model;
    assert(width == 4);
    switch (behind(address, 0x1b) - registers)
    {
        case 0:
            return 0x010000ed;
        case 4:
            return m.live;
        case 0x24:
            return m.reasons;
        default:
            assert(false);
            return 0;
    }
}

extern "C" void ll_pci_write(ll_u64 address, unsigned width, ll_u64 value)
{
    auto& m = bench->model;
    const u64 offset = behind(address, 0x1b) - registers;
    assert(width == (offset < 0x80 ? 4 : 8));
    switch (offset)
    {
        case 4:
            m.live = ~static_cast<u32>(value);
            return;
        case 0x60:
            m.raise(static_cast<u32>(value));
            return;
        case 0x64:
            m.reasons &= ~static_cast<u32>(value);
            return;
        case 0x80:
            m.source = value;
            return;
        case 0x88:
            m.target = value;
            return;
        case 0x90:
            m.count = value;
            return;
        case 0x98:
            if (value & 2)
            {
                std::memcpy(m.memory_at(m.target), m.buffer.data(), m.count);
            }
            else
            {
                std::memcpy(m.buffer.data(), m.memory_at(m.source), m.count);
            }
            m.raise(0x100);
            return;
        default:
            assert(false);
    }
}

void execute()
{
    if (!setjmp(ended))
    {
        ll_pci_entry();
        assert(false);
    }
}

// The fixture against the model, restarted in the same memory.
void teaching_device()
{
    Bench b;
    bench = &b;
    const auto before = b.frames.used_frames();
    for (const bool messages : {true, false})
    {
        b.model = {};
        b.model.messages = messages;
        auto& worker = b.start();
        execute();
        assert(worker.end() == End::stopped && !worker.link().attached() && b.model.fences == 1 && b.model.orderly);
        assert(worker.text() == (messages ? "line=2 transfers=3 messages=1" : "line=2 transfers=3 messages=0"));
        assert(b.model.writes == 0 && b.frames.used_frames() == before);
    }
    b.model = {};
    auto& worker = b.start(3);
    execute();
    assert(worker.end() == End::fault && worker.text() == "failed: stopped during a transfer");
    // Its coherent memory outlived it, until the worker gives it back.
    assert(b.frames.used_frames() == before + 2);
    b.memory->trim();
    assert(b.frames.used_frames() == before);
    const auto& s = *b.memory->storage();
    assert(std::all_of(s.heap[1], s.heap[1] + heap_run, [](u8 byte) { return !byte; }));
    assert(!s.wire.header.generation && s.bus[1] == reinterpret_cast<uptr>(s.heap[1]) && s.runs == 2);
    // A card that keeps its old addresses: the next generation gets another heap, and nobody gets the old one.
    b.owner.attempts = 0;
    b.model = {};
    b.model.result = Fence::lingering;
    const auto* old = s.heap[0];
    b.start().finish(End::fault);
    assert(b.service->end() == End::fault && b.service->lingering() && !b.model.orderly && !b.owner.blocked);
    b.memory->trim();
    assert(b.memory->renew() && s.runs == 2 && s.heap_pages() == 32 && s.heap[0] != old);
    assert(s.bus[0] == reinterpret_cast<uptr>(s.heap[0]) && b.frames.used_frames() == before + 32);
    b.model = {};
    b.start();
    assert(!b.status({.operation = LL_HELLO}));
    b.service->finish(End::fault);
    assert(!b.service->lingering());
    b.owner.attempts = 3;
    // A function that is taken, then one whose transfers do not end.
    b.model = {};
    b.model.reject = true;
    assert(b.start().end() == End::refused && b.model.fences == 1 && b.owner.attempts == 4);
    b.owner.attempts = 0;
    b.model = {};
    b.model.result = Fence::confined;
    b.start().finish(End::fault);
    assert(b.service->end() == End::quarantined && b.owner.blocked);
    b.memory->abandon();
    b.memory.reset();
    assert(b.frames.used_frames() == before + 32);
    bench = nullptr;
}

ll_message write(u32 offset, u32 length, u64 value)
{
    return {.operation = LL_PCI_CONFIG, .value = value, .offset = offset, .length = length, .flags = 1};
}

void configuration()
{
    Bench b;
    b.model.edu = false;
    b.start();
    assert(!b.status({.operation = LL_HELLO}));
    const auto read = [&](u32 offset, u32 length)
    {
        const auto reply = b.call({.operation = LL_PCI_CONFIG, .offset = offset, .length = length});
        assert(reply && !reply->status);
        return reply->value;
    };
    assert(read(0, 4) == 0x11e81234 && read(2, 2) == 0x11e8 && read(1, 1) == 0x12);
    for (const auto& bad :
         {write(0x50, 3, 0),
          write(0x51, 2, 0),
          write(0x1000, 4, 0),
          write(0xffe, 4, 0),
          write(0x50, 1, 0x100),
          write(0x50, 2, 0x10000),
          write(0x50, 4, u64{1} << 32),
          ll_message{.operation = LL_PCI_CONFIG, .length = 4, .flags = 2},
          ll_message{.operation = LL_PCI_CONFIG, .value = 1, .length = 4}})
    {
        assert(b.status(bad) == LL_INVALID);
    }
    // Header, message control, power state, MSI-X control, a reset by the back door and virtual functions.
    for (const auto& kept :
         {write(4, 2, 6),
          write(0x10, 4, 0),
          write(0x3c, 1, 5),
          write(0x42, 2, 1),
          write(0x64, 2, 3),
          write(0x72, 2, 0x8000),
          write(0x88, 2, 0xa810),
          write(0x90 + 0x04, 4, 1),
          write(0xe4, 1, 1),
          write(0x148, 2, 1)})
    {
        assert(b.status(kept) == LL_DENIED && !b.model.writes);
    }
    // Cache line size, a vendor's own register, device control, and an event cleared on purpose.
    assert(!b.status(write(0x0c, 1, 16)) && b.model.space[3] == 16);
    assert(!b.status(write(0xc1, 1, 0x5a)) && b.model.space[0x30] == 0x5a00);
    assert(!b.status(write(0x88, 2, 0x2830)) && b.model.space[0x22] == 0x2830);
    b.model.space[0x22] = 0x00012830;
    assert(!b.status(write(0x8a, 2, 1)) && b.model.space[0x22] == 0x00012830);
    assert(!b.status(write(0x200, 4, 7)) && b.model.space[0x80] == 7);
    // Without an answer about the capabilities no register is safe.
    b.model.unknown = true;
    assert(b.status(write(0xc1, 1, 0x66)) == LL_DENIED && b.model.space[0x30] == 0x5a00);
    assert(b.service->live());
}

void addresses()
{
    Bench b;
    b.model.edu = false;
    b.start();
    assert(!b.status({.operation = LL_HELLO}));
    const auto map = [&](u32 bar, u64 offset, u32 length, u32 flags = 0)
    { return *b.call({.operation = LL_PCI_MAP, .value = offset, .offset = bar, .length = length, .flags = flags}); };
    auto& pages = b.model.pages;
    // The interrupt table and its pending bits read as zero, everything around them is there.
    const auto all = map(0, 0, 0x100000);
    assert(!all.status && all.value == LL_PCI_BAR_BASE);
    const auto leaf = [&](u64 page) { return pages.lookup(static_cast<uptr>(all.value + page * LL_PAGE)); };
    const auto hidden = reinterpret_cast<uptr>(b.memory->storage()->zeros) | x86::ro;
    assert(leaf(0) == (registers | x86::rw | 0x18) && leaf(2) == (registers + 0x2000) + (x86::rw | 0x18));
    assert(leaf(3) == hidden && leaf(5) == hidden && leaf(4) == (registers + 0x4000) + (x86::rw | 0x18));
    assert(leaf(255) && !leaf(256));
    // The table stays hidden when it is not the BAR that brings the page.
    b.model.space[0x74 / 4] = 0x2;
    const auto shared = map(2, 0, 0x20);
    assert(!shared.status && pages.lookup(static_cast<uptr>(shared.value - 0x800)) == hidden);
    assert(!b.status({.operation = LL_PCI_UNMAP, .value = shared.value}));
    b.model.space[0x74 / 4] = 0x3000;
    // The next one leaves a gap. A small BAR keeps its place within the page.
    const auto small = map(2, 0x10, 0x20, LL_PCI_WRITE_COMBINING);
    assert(!small.status && small.value == all.value + 257 * LL_PAGE + 0x810);
    assert(pages.lookup(static_cast<uptr>(small.value)) == (0xe0000000 | x86::rw | 0x80));
    assert(map(0, 0, 0x100001).status == LL_INVALID && map(0, 0x100000, 1).status == LL_INVALID);
    assert(map(0, ~u64{0}, 1).status == LL_INVALID && map(0, 0, 0).status == LL_INVALID);
    assert(map(0, 0, 1, LL_PCI_WRITE_COMBINING).status == LL_INVALID && map(2, 0, 1, 2).status == LL_INVALID);
    assert(map(4, 0, 1).status == LL_INVALID && map(1, 0, 1).status == LL_UNSUPPORTED && map(9, 0, 1).status);
    assert(!b.status({.operation = LL_PCI_UNMAP, .value = small.value}));
    assert(b.status({.operation = LL_PCI_UNMAP, .value = small.value}) == LL_INVALID);
    assert(!pages.lookup(static_cast<uptr>(small.value)));
    assert(map(2, 0, 1).value == all.value + 257 * LL_PAGE + 0x800);

    const auto before = b.frames.used_frames();
    const auto coherent = [&](u32 length, u64 last)
    { return *b.call({.operation = LL_PCI_COHERENT, .value = last, .length = length}); };
    const auto first = coherent(LL_PAGE + 1, ~u64{0}),
               second = coherent(1, reinterpret_cast<uptr>(ram) + sizeof(ram) - 1);
    assert(!first.status && first.auxiliary == LL_PCI_COHERENT_BASE && !second.status);
    assert(second.auxiliary == LL_PCI_COHERENT_BASE + 3 * LL_PAGE && b.frames.used_frames() == before + 3);
    assert(coherent(1, reinterpret_cast<uptr>(ram) - 1).status == LL_NO_MEMORY);
    assert(coherent(0, ~u64{0}).status == LL_NO_MEMORY && coherent(~u32{0}, ~u64{0}).status == LL_NO_MEMORY);
    assert(b.status({.operation = LL_PCI_COHERENT_FREE, .value = first.auxiliary + LL_PAGE}) == LL_INVALID);
    assert(!b.status({.operation = LL_PCI_COHERENT_FREE, .value = first.auxiliary}));
    assert(b.frames.used_frames() == before + 1 && !pages.lookup(LL_PCI_COHERENT_BASE));
    assert(coherent(1, ~u64{0}).auxiliary == LL_PCI_COHERENT_BASE);
}

void vectors()
{
    Bench b;
    b.start();
    assert(!b.status({.operation = LL_HELLO}));
    const auto ask = [&](u32 count, u32 kinds)
    { return *b.call({.operation = LL_PCI_VECTORS, .length = count, .flags = kinds}); };
    assert(ask(33, 7).status == LL_INVALID && ask(1, 8).status == LL_INVALID && ask(0, 1).status == LL_INVALID);
    assert(ask(4, LL_PCI_MSIX).status == LL_UNSUPPORTED && ask(1, 0).status == LL_UNSUPPORTED);
    // The best kind that works, and one vector when it is not MSI-X.
    const auto granted = ask(4, 7);
    assert(!granted.status && granted.length == 1 && granted.flags == LL_PCI_MSI);
    assert(ask(1, 7).status == LL_INVALID && b.status({.operation = LL_PCI_RESET}) == LL_DENIED);
    assert(!b.status({.operation = LL_PCI_MASK, .flags = 1}) && b.model.masked);
    assert(!ask(0, 0).status && !b.model.lines);
    assert(b.status({.operation = LL_PCI_RESET}) == LL_UNSUPPORTED && b.model.resets == 1);
    // Without vectors there is nothing to mask.
    assert(!b.call({.operation = LL_PCI_MASK}) && b.service->end() == End::protocol);
}

// Ethernet over a card of the driver's own: the link comes from the driver, and so does the news of a sent frame.
void ethernet()
{
    Bench b;
    auto& worker = b.start(0, LL_PCI | LL_ETHERNET);
    auto& net = b.memory->storage()->region;
    assert(!b.status({.operation = LL_HELLO}));
    // Probing sleeps long before there is a link.
    assert(b.wait() && !worker.link().attached() && !b.port.up());
    worker.resume(b.now += LL_TICK_NS, false);
    assert(worker.waiting());
    worker.interrupt(0);
    worker.resume(b.now, false);
    assert(worker.waiting());
    worker.interrupt(0x80000001);
    worker.interrupt(2);
    worker.resume(b.now, false);
    auto event = b.event();
    assert(event.operation == LL_IRQ && event.auxiliary == 0x80000003);
    net.link =
        {.generation = worker.generation(), .mac = {0x52, 0x54, 0, 1, 2, 3}, .up = 1, .reserved = 0, .stats = {}};
    assert(b.wait() && worker.link().attached() && b.port.up() && b.port.config().mac[5] == 3);
    std::array<std::byte, 60> frame{};
    assert(b.port.try_transmit(frame) && b.port.try_transmit(frame));
    worker.resume(b.now, false);
    assert(b.event().operation == LL_NET_WAKE);
    ll_frame_release(&net.tx);
    ll_frame_release(&net.tx);
    // One frame left the card, the other is still on its way.
    assert(b.wait(1) && b.port.pending() == 1 && b.port.reap(8).value().completed == 1);
    // Received frames that fill their ring. The driver hears of the room once all are taken.
    for (usize i = 0; i < LL_NET_COUNT; ++i)
    {
        assert(ll_frame_put(&net.rx, worker.generation(), reinterpret_cast<const u8*>(frame.data()), 60) == 1);
    }
    worker.resume(b.now += 5 * LL_TICK_NS, false);
    assert(b.event().operation == LL_TIMER && b.wait(1));
    for (usize i = 0; i < LL_NET_COUNT; ++i)
    {
        assert(!b.port.emptied() && b.port.receive(frame).value() == 60);
    }
    assert(b.port.emptied());
    worker.resume(b.now, false);
    assert(b.event().operation == LL_NET_WAKE && b.wait(1) && !b.port.emptied());
    net.link.up = 0;
    worker.resume(b.now += 5 * LL_TICK_NS, false);
    assert(b.event().operation == LL_TIMER && b.wait(2) && !b.port.pending() && !b.port.up());
    // It is told once to stop, and may still sleep for a while.
    worker.resume(b.now, true);
    assert(b.event().operation == LL_SHUTDOWN && b.wait(2));
    worker.resume(b.now += 5 * LL_TICK_NS, true);
    assert(b.event().operation == LL_TIMER && b.wait(2));
    worker.resume(b.now += 5 * LL_TICK_NS, true);
    assert(b.event().operation == LL_TIMER);
    assert(!b.call({.operation = LL_STOP}) && worker.end() == End::stopped && !b.port.up());

    Bench late;
    late.start(0, LL_PCI | LL_ETHERNET);
    assert(!late.status({.operation = LL_HELLO}) && late.wait());
    late.service->resume(late.now, true);
    assert(late.event().operation == LL_SHUTDOWN && late.wait());
    late.service->resume(late.now += 2'900'000'000, true);
    assert(late.event().operation == LL_TIMER && late.wait());
    late.service->resume(late.now += 100'000'000, true);
    assert(late.service->end() == End::protocol);

    // More completions than frames, a link that disappears, and a stop that nobody asked for.
    for (const int fault : {0, 1, 2})
    {
        Bench bad;
        bad.start(0, LL_PCI | LL_ETHERNET);
        assert(!bad.status({.operation = LL_HELLO}));
        auto& link = bad.memory->storage()->region.link;
        link = {.generation = bad.service->generation(), .mac = {2}, .up = 1, .reserved = 0, .stats = {}};
        if (fault == 0)
        {
            assert(!bad.wait(1));
        }
        else if (fault == 1)
        {
            assert(bad.wait());
            bad.service->resume(bad.now += 5 * LL_TICK_NS, false);
            static_cast<void>(bad.event());
            link.generation = 0;
            assert(!bad.wait());
        }
        else
        {
            assert(!bad.call({.operation = LL_STOP}));
        }
        assert(bad.service->end() == End::protocol && !bad.port.up());
    }
}

void manifests()
{
    Bench b;
    const auto described = [&]
    {
        b.policy.manifest = sha256(b.description);
        return describe_pci(b.description, b.policy, LL_X86_64);
    };
    assert(described().value().matches == 1 && pci_match(b.description, 0).id == 0x11e81234);
    assert(!describe_pci(b.description, b.policy, LL_AARCH64));
    for (usize word = 0; word < 16; ++word)
    {
        // Heap and service are the package's choice, within limits.
        b.description[4 * word] ^= word == 8 ? 1 : word == 5 ? 4 : 1;
        assert(!described());
        b.description[4 * word] ^= word == 8 ? 1 : word == 5 ? 4 : 1;
    }
    b.description[20] = LL_PCI | LL_ETHERNET;
    b.description[33] = LL_PCI_HEAP_PAGES >> 8;
    b.description[32] = 0;
    assert(described().value().heap_pages == LL_PCI_HEAP_PAGES);
    b.description[32] = 16;
    assert(!described());
    b.description[32] = 0;
    b.policy.manifest[0] ^= 1;
    assert(!describe_pci(b.description, b.policy, LL_X86_64));
    assert(!describe_pci(Bytes(b.description).first(64), b.policy, LL_X86_64));
    // A domain never gets less memory than its package names.
    assert(!domain::Memory<PciStorage>(b.frames, LL_PCI_HEAP_PAGES).storage());
}

// A driver that calls without end is stopped, a long probe is not.
void limits()
{
    Bench b;
    b.start();
    assert(!b.status({.operation = LL_HELLO}));
    for (usize i = 0; i < 1000; ++i)
    {
        assert(!b.status({.operation = LL_PCI_CONFIG, .length = 4}));
    }
    assert(b.wait());
    b.service->resume(b.now += 5 * LL_TICK_NS, false);
    static_cast<void>(b.event());
    for (usize i = 0; i < 1024; ++i)
    {
        assert(b.call({.operation = LL_CLOCK}));
    }
    assert(b.service->live() && !b.call({.operation = LL_CLOCK}) && b.service->end() == End::timeout);

    Bench quiet;
    quiet.start();
    assert(!quiet.status({.operation = LL_HELLO}));
    for (usize i = 0; i < 9; ++i)
    {
        quiet.service->trap(Exit::timer);
        assert(quiet.service->live());
    }
    quiet.service->trap(Exit::timer);
    assert(quiet.service->end() == End::timeout && quiet.service->watchdog_fired());
}

// A graphics domain's view of its buffers takes tables only when it needs them.
void views()
{
    static std::array<Table, 4> tables;
    Window<x86::leaf, 3, LL_VIEW_BASE> window;
    window.initialize({tables.data(), 1});
    const uptr edge = LL_VIEW_BASE + 0x200000 - LL_PAGE;
    assert(window.missing(edge, 2) == 2 && window.missing(edge, 1) == 1 && !window.map(edge, 0x5000, 2, Access::data));
    assert(!window.lookup(edge));
    window.add(tables[1]);
    window.add(tables[2]);
    assert(window.spares() == 2);
    assert(window.map(edge, 0x5000, 2, Access::data) && !window.missing(edge, 2) && !window.spares());
    assert(window.lookup(edge + LL_PAGE) == x86::leaf(0x6000, Access::data) && !window.lookup(edge + 2 * LL_PAGE));
    assert(!window.map(edge, 0x9000, 1, Access::data));
    window.unmap(edge, 2);
    assert(!window.lookup(edge) && !window.missing(edge, 2));
    assert(!window.map(LL_VIEW_BASE + window.size - LL_PAGE, 0x5000, 2, Access::data));
}
} // namespace

void pci_tests()
{
    views();
    manifests();
    teaching_device();
    configuration();
    addresses();
    vectors();
    ethernet();
    limits();
}

#include "arch/x86_64/domain_memory.hpp"
#include "domain/boot.hpp"
#include "domain/service.hpp"

#include <algorithm>
#include <cassert>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace ok;
using namespace ok::domain;

namespace
{
#include "fixture.inc"

Policy approved()
{
    Policy result{.authority = Authority::exact};
    std::memcpy(result.image.data(), approved_image, 32);
    std::memcpy(result.manifest.data(), approved_manifest, 32);
    return result;
}

struct Model
{
    u32 regs[64]{}, bar[64]{};
    bool reserved{}, mapped{}, enabled{}, fail_map{}, shared{}, reset_stuck{}, corrupt_used{}, flushed{}, no_flush{};
    u32 pages{}, pending{}, resets{}, submissions{}, releases{}, publications{};
    bool pinned{}, writing{};
    bool firmware{}, remapped{};

    Model()
    {
        regs[0] = LL_PCI_ID;
        regs[1] = 0x100003;
        regs[8] = 0xfe00000c;
        regs[15] = 0x10b;
        regs[13] = 0x40;
        for (u32 i = 1; i <= 3; ++i)
        {
            const u32 cap = 16 + (i - 1) * 8;
            regs[cap] = 9 | ((i < 3 ? (cap + 8) * 4 : 0) << 8) | ((i == 2 ? 20 : 16) << 16) | (i << 24);
            regs[cap + 1] = 4;
            regs[cap + 2] = i == 1 ? 0 : i == 2 ? 0x3000 : 0x1000;
            regs[cap + 3] = 4096;
        }
        bar[24] = 128;
    }

    bool publish(Storage&)
    {
        ++publications;
        return true;
    }

    void permissions(u32 next, bool dma, bool write)
    {
        pages = next;
        pinned = dma;
        writing = write;
    }

    bool retire()
    {
        flushed = !no_flush;
        return flushed;
    }

    u32 config(u32 reg)
    {
        assert(reg < 256 && reg % 4 == 0);
        if (reg == 32 && regs[8] == ~0u)
        {
            return 0xffffc00c;
        }
        return regs[reg / 4];
    }

    void configure(u32 reg, u32 value)
    {
        assert(reserved);
        if (reg == 4)
        {
            value |= 0x100000;
        }
        else
        {
            assert(!(regs[1] & 7));
        }
        regs[reg / 4] = value;
    }

    bool reserve(u8 line)
    {
        if (shared || reserved)
        {
            return false;
        }
        assert(line == 11);
        reserved = true;
        return true;
    }

    bool firmware_owner() const
    {
        return firmware;
    }

    bool confined() const
    {
        return remapped;
    }

    bool map(u64 base)
    {
        assert(base == 0xfe000000);
        mapped = !fail_map;
        return mapped;
    }

    void mask()
    {
        enabled = false;
    }

    void unmask()
    {
        assert(reserved);
        enabled = true;
    }

    void release()
    {
        assert(!enabled && !(regs[1] & 4));
        reserved = mapped = false;
        ++releases;
    }

    u32 read(u32 reg, u32)
    {
        assert(mapped);
        if (reg == 4)
        {
            return bar[0] ? 1 : 32;
        }
        if (reg == 0x1000)
        {
            return std::exchange(pending, 0);
        }
        assert(reg < 64);
        return bar[reg];
    }

    void write(u32 reg, u32 width, u32 value)
    {
        assert(mapped);
        if (reg == 20 && !value)
        {
            assert(!enabled);
            ++resets;
            if (reset_stuck)
            {
                return;
            }
            bar[28] = 0;
        }
        if (reg == 0x3000)
        {
            assert(enabled && (regs[1] & 4) && width == 2 && !value);
            ++submissions;
            return;
        }
        assert(reg < 64);
        bar[reg] = value;
    }

    void complete(Storage& s)
    {
        assert(pinned && !writing && enabled && !pending);
        const auto base = reinterpret_cast<uptr>(&s.queue);
        for (u32 reg : {32u, 40u, 48u})
        {
            assert((bar[reg] | (u64{bar[reg + 4]} << 32)) == base + (reg == 32 ? 0 : reg == 40 ? 128 : 192));
        }
        auto& q = s.queue;
        assert(q.available == q.consumed + 1 && q.heads[q.consumed] == 0);
        assert(q.descriptors[1].address == reinterpret_cast<uptr>(s.dma.data));
        for (usize i = 0; i < sizeof(s.dma.data); ++i)
        {
            s.dma.data[i] = static_cast<u8>(i ^ 0xa5);
        }
        s.dma.status = 0;
        q.used[q.consumed] = {corrupt_used ? 8u : 0u, 513};
        ++q.consumed;
        pending = 1;
    }
};

struct Session
{
    Supervisor owner{};
    Storage storage{};
    Model board{};
    Service<Model> worker{owner, storage, board};
    u64 sequence{};

    void start()
    {
        assert(worker.start(fixture, manifest, approved(), 0));
    }

    ll_message issue(u16 op, u32 length = 0, u64 handle = 0, u32 offset = 0, u64 value = 0)
    {
        auto& x = storage.wire;
        ll_message r{};
        r.operation = op;
        r.size = sizeof(r);
        r.sequence = ++sequence;
        r.generation = worker.generation();
        r.handle = handle ? handle : x.header.device;
        r.length = length;
        r.offset = offset;
        r.value = value;
        assert(ll_put(&x.commands, &r) == 1);
        worker.trap();
        if (worker.live())
        {
            assert(ll_get(&x.replies, &r) == 1);
        }
        return r;
    }

    void open()
    {
        start();
        issue(LL_HELLO);
        assert(worker.live());
    }

    void ended(End reason)
    {
        assert(!worker.live() && worker.report().end == reason && !owner.occupied);
        assert(!worker.report().charged && !board.enabled && board.flushed && board.releases == 1);
        assert(board.regs[1] == 0x100003 && board.regs[8] == 0xfe00000c && !board.regs[9]);
        auto* bytes = reinterpret_cast<u8*>(&storage);
        assert(std::all_of(bytes, bytes + sizeof(storage), [](u8 b) { return !b; }));
    }
};

void admission()
{
    const Digest abc = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    const u8 input[] = {'a', 'b', 'c'};
    assert(sha256(input) == abc);
    const auto refuse = [](Bytes file, Bytes desc, Policy policy)
    {
        Session s;
        assert(!s.worker.start(file, desc, policy, 0));
        assert(!s.worker.live() && !s.board.publications && !s.board.reserved && !s.owner.occupied);
    };
    refuse(fixture, manifest, {});
    auto policy = approved();
    policy.authority = Authority::signed_manifest;
    refuse(fixture, manifest, policy);
    refuse({}, manifest, approved());
    refuse(fixture, {}, approved());
    auto m = std::to_array(manifest);
    ++m[12];
    refuse(fixture, m, approved());
    policy = approved();
    policy.manifest = sha256(m);
    refuse(fixture, m, policy);
    auto altered = std::to_array(fixture);
    ++altered[LL_PAGE];
    refuse(altered, manifest, approved());
    for (const usize field :
         {4, 5, 16, 18, 27, 32, 47, 56, 64, 68, 72, 80, 96, 104, 112, static_cast<int>(sizeof(fixture) - 124)})
    {
        auto bytes = std::to_array(fixture);
        bytes[field] ^= 0x40;
        policy = approved();
        policy.image = sha256(bytes);
        refuse(bytes, manifest, policy);
    }
    Session s;
    s.start();
    auto h = s.storage.wire.header;
    assert(ll_compatible(&h));
    ++h.minor;
    assert(ll_compatible(&h));
    for (auto field : {0, 4, 8, 12, 20, 40, 44, 48, 52, 60})
    {
        auto bad = h;
        reinterpret_cast<u8*>(&bad)[field] ^= 0x80;
        assert(!ll_compatible(&bad));
    }
    s.storage.wire.header.size--;
    s.issue(LL_HELLO);
    s.ended(End::protocol);
}

void rings()
{
    ll_ring ring{};
    ring.head = ring.tail = ll_le32(~u32{1});
    ll_message item{};
    for (u32 i = 0; i < LL_SLOTS; ++i)
    {
        item.sequence = i;
        assert(ll_put(&ring, &item) == 1);
    }
    assert(ll_put(&ring, &item) == 0);
    for (u32 i = 0; i < LL_SLOTS; ++i)
    {
        assert(ll_get(&ring, &item) == 1 && item.sequence == i);
    }
    assert(ll_get(&ring, &item) == 0);
    ring.tail = ll_le32(7);
    assert(ll_get(&ring, &item) < 0 && ll_put(&ring, &item) < 0);
    ring = {};
    std::thread producer(
        [&]
        {
            for (u64 i = 1; i <= 20000; ++i)
            {
                ll_message record{};
                record.sequence = i;
                record.value = ~i;
                while (!ll_put(&ring, &record))
                {
                    std::this_thread::yield();
                }
            }
        }
    );
    for (u64 i = 1; i <= 20000; ++i)
    {
        while (!ll_get(&ring, &item))
        {
            std::this_thread::yield();
        }
        assert(item.sequence == i && item.value == ~i);
    }
    producer.join();
}

void net_pci()
{
    for (u32 trial = 0; trial < 3; ++trial)
    {
        Model bus;
        bus.regs[0] = LL_NET_PCI_ID;
        bus.regs[32] |= 0xa000;
        bus.regs[40] = 9 | (16 << 16) | (4 << 24);
        bus.regs[41] = 4;
        bus.regs[42] = trial == 1 ? 0x1000 : 0x2000;
        bus.regs[43] = 4096;
        bus.regs[28] = trial == 2 ? 0 : 4;
        BlockLease<Model, LL_NET_PCI_ID> device(bus);
        assert(device.claim().ok() == (trial == 0));
        if (!trial)
        {
            assert(device.master() && (bus.regs[1] & 4));
            assert(device.fence() == Fence::drained && bus.resets == 1 && !(bus.regs[1] & 7));
        }
        assert(!bus.reserved);
    }
}

void failures()
{
    {
        Session s;
        s.board.firmware = true;
        s.board.regs[1] |= 4;
        s.board.bar[20] = 15;
        s.open();
        assert(s.board.resets == 1 && !(s.board.regs[1] & 4));
        s.issue(LL_STOP);
        s.ended(End::stopped);
    }
    {
        // Firmware ended its tenure without a device reset.
        Session s;
        s.board.firmware = true;
        s.board.bar[20] = 11;
        s.open();
        assert(s.board.resets == 1);
        s.issue(LL_STOP);
        s.ended(End::stopped);
    }
    {
        Session s;
        s.open();
        Service<Model> duplicate(s.owner, s.storage, s.board);
        assert(!duplicate.start(fixture, manifest, approved(), 0));
        assert(s.worker.live() && s.board.publications == 1);
        s.issue(LL_STOP);
        s.ended(End::stopped);
    }
    {
        Session s;
        s.open();
        assert(s.issue(LL_ALLOC, ~0u).status == LL_NO_MEMORY);
        const auto a = s.issue(LL_ALLOC, 1);
        for (u32 i = 1; i < LL_ARENA_PAGES; ++i)
        {
            assert(s.issue(LL_ALLOC, LL_PAGE).status == LL_OK);
        }
        assert(s.issue(LL_ALLOC, 1).status == LL_NO_MEMORY && s.worker.report().pages == 4 && s.board.pages == 15);
        s.storage.arena[0][0] = 42;
        s.issue(LL_FREE, 0, a.handle);
        assert(!s.storage.arena[0][0] && s.board.pages == 14);
        const auto b = s.issue(LL_ALLOC, 1);
        assert(a.handle != b.handle);
        s.issue(LL_FREE, 0, a.handle);
        s.ended(End::protocol);
    }
    {
        Session s;
        s.open();
        s.issue(LL_FREE, 0, ~u64{0}, ~0u);
        s.ended(End::protocol);
    }
    {
        Session s;
        s.open();
        s.worker.tick();
        assert(s.worker.live());
        s.worker.tick();
        s.ended(End::timeout);
        assert(s.worker.report().stalled_ticks == 2 && s.worker.report().peak == sizeof(Storage));
        const auto old = s.worker.generation();
        s.worker.interrupt(old);
        for (unsigned i = 0; i < 4; ++i)
        {
            Model next;
            Service restarted(s.owner, s.storage, next);
            if (i == 3)
            {
                assert(!restarted.start(fixture, manifest, approved(), 0));
                break;
            }
            assert(restarted.start(fixture, manifest, approved(), 0));
            restarted.interrupt(old);
            assert(restarted.live() && !restarted.report().interrupts);
            restarted.fault();
        }
    }
    for (int i = 0; i < 7; ++i)
    {
        Session s;
        if (i == 0)
        {
            s.board.fail_map = true;
        }
        if (i == 1)
        {
            s.board.shared = true;
        }
        if (i == 2)
        {
            s.board.regs[1] |= 4;
        }
        if (i == 3)
        {
            s.board.regs[16] ^= 0x2000;
        }
        if (i == 4)
        {
            s.board.regs[18] = 4;
        }
        if (i == 5)
        {
            s.board.bar[20] = 15;
        }
        if (i == 6)
        {
            s.board.regs[8] = 0;
        }
        const auto before = std::to_array(s.board.regs);
        assert(!s.worker.start(fixture, manifest, approved(), 0));
        assert(!s.board.reserved && !s.owner.occupied && std::to_array(s.board.regs) == before);
    }
    for (int i = 0; i < 8; ++i)
    {
        Session s;
        s.open();
        if (i == 0)
        {
            s.issue(LL_MMIO_READ, 2, 0, 3);
        }
        if (i == 1)
        {
            s.issue(LL_MMIO_WRITE, 4, 0, 32, 0x1000);
        }
        if (i == 2)
        {
            s.issue(LL_PCI_READ, 4, 0, 0x20);
        }
        if (i == 3)
        {
            s.issue(LL_PCI_READ, 4, ~u64{0}, 0);
        }
        if (i == 4)
        {
            s.issue(LL_ARM, 0, 0, 0, ~u64{0});
        }
        if (i == 5)
        {
            s.issue(LL_IRQ_ACK, 0, 0, 0, 1);
        }
        if (i == 6)
        {
            --s.sequence;
            s.issue(LL_ALLOC, 1);
        }
        if (i == 7)
        {
            s.issue(LL_WAIT);
        }
        s.ended(End::protocol);
    }
    {
        Session s;
        s.open();
        s.issue(LL_ARM, 0, 0, 0, 1);
        s.worker.tick();
        s.issue(LL_WAIT);
        assert(!s.worker.waiting());
        ll_message event{};
        assert(ll_get(&s.storage.wire.events, &event) == 1 && event.operation == LL_TIMER);
        s.issue(LL_STOP);
        s.ended(End::stopped);
    }
    {
        Session s;
        s.open();
        s.board.no_flush = true;
        s.worker.fault();
        assert(
            s.owner.occupied && s.owner.blocked && s.worker.report().charged && s.worker.report().end == End::unsafe
        );
    }
}

enum class Injection
{
    normal,
    late,
    timeout,
    corrupt,
    payload,
    hang,
    descriptor,
    reset,
    confined,
    wrong_ack,
    pressure
};
Session* active;
Injection injection;
extern "C" void ll_entry();

extern "C" ll_exchange* ll_host_exchange()
{
    return &active->storage.wire;
}

extern "C" ll_block_page* ll_host_dma()
{
    return &active->storage.dma;
}

extern "C" u8* ll_host_arena()
{
    return active->storage.arena[0];
}

void host_dispatch()
{
    auto& s = *active;
    auto& x = s.storage.wire;
    auto& cmd = x.commands.slot[(x.commands.tail - 1) & (LL_SLOTS - 1)];
    const auto op = cmd.operation;
    if (injection == Injection::descriptor && op == LL_NOTIFY)
    {
        s.storage.dma.descriptors[1].address++;
    }
    if (injection == Injection::wrong_ack && op == LL_IRQ_ACK)
    {
        ++cmd.value;
    }
    s.worker.trap();
    if (!s.worker.live())
    {
        return;
    }
    if (op == LL_NOTIFY && injection == Injection::hang)
    {
        s.worker.tick();
        s.worker.tick();
    }
    if (op == LL_NOTIFY && injection == Injection::late)
    {
        s.board.complete(s.storage);
        s.worker.interrupt(s.worker.generation());
        assert(!s.board.enabled && s.worker.live());
    }
    if (!s.worker.waiting())
    {
        return;
    }
    if (!s.board.submissions)
    {
        s.worker.tick();
        assert(!s.worker.waiting());
        return;
    }
    if (injection == Injection::timeout || injection == Injection::reset || injection == Injection::confined)
    {
        s.board.reset_stuck = injection != Injection::timeout;
        s.board.remapped = injection == Injection::confined;
        for (int i = 0; i < 50; ++i)
        {
            s.worker.tick();
        }
        return;
    }
    s.board.corrupt_used = injection == Injection::corrupt;
    s.board.complete(s.storage);
    if (injection == Injection::payload)
    {
        ++s.storage.dma.data[511];
    }
    if (injection == Injection::pressure)
    {
        x.events.tail = x.events.head + LL_SLOTS;
    }
    s.worker.interrupt(s.worker.generation());
    assert(!s.board.enabled);
    if (injection == Injection::pressure)
    {
        x.events.head = x.events.tail;
        s.worker.tick();
    }
}

std::jmp_buf continuation;

extern "C" void ll_host_enter()
{
    host_dispatch();
    if (!active->worker.live())
    {
        std::longjmp(continuation, 1);
    }
}

void execute()
{
    if (setjmp(continuation) == 0)
    {
        ll_entry();
        assert(false);
    }
}

void loop()
{
    for (auto mode :
         {Injection::normal,
          Injection::late,
          Injection::timeout,
          Injection::corrupt,
          Injection::payload,
          Injection::hang,
          Injection::descriptor,
          Injection::reset,
          Injection::confined,
          Injection::wrong_ack,
          Injection::pressure})
    {
        Session s;
        active = &s;
        injection = mode;
        s.start();
        execute();
        const auto& result = s.worker.report();
        if (mode == Injection::reset || mode == Injection::confined)
        {
            const auto outcome = mode == Injection::reset ? End::unsafe : End::quarantined;
            assert(
                s.owner.blocked && s.owner.occupied && result.end == outcome && result.charged && !s.board.enabled
                && s.board.reserved && !(s.board.regs[1] & 4)
            );
            continue;
        }
        if (mode == Injection::corrupt)
        {
            s.ended(End::device);
        }
        else if (mode == Injection::payload)
        {
            s.ended(End::fault);
        }
        else if (mode == Injection::hang || mode == Injection::timeout)
        {
            s.ended(End::timeout);
        }
        else if (mode == Injection::descriptor || mode == Injection::wrong_ack)
        {
            s.ended(End::protocol);
        }
        else
        {
            s.ended(End::stopped);
            assert(result.interrupts == 2 && result.timers == 1 && s.board.submissions == 2);
        }
        assert(s.board.resets == 1 && (!s.board.submissions) == (mode == Injection::descriptor));
    }
}

unsigned flushes{};

void mock_flush()
{
    ++flushes;
}

void mappings()
{
    using namespace ok::domain::x86;
    u32 writes[4]{};
    usize n = 0;
    const auto output = [&](u16 port, u8 data)
    {
        assert(n < 4);
        writes[n++] = (u32{port} << 8) | data;
    };
    start_probe_clock(output);
    arch::x86::Pit::stop(output);
    assert(n == 4 && writes[0] == 0x4334 && writes[1] == 0x409b && writes[2] == 0x402e && writes[3] == 0x4330);
    static Translation<mock_flush> root;
    static Storage pool;
    static Table boot, level, low, high;
    boot.entries[511] = reinterpret_cast<uptr>(&level) | 3;
    level.entries[510] = reinterpret_cast<uptr>(&low) | 3;
    level.entries[511] = reinterpret_cast<uptr>(&high) | 3;
    for (usize i = 0; i < 512; ++i)
    {
        low.entries[i] = (i << 21) | 0xe3;
    }
    const auto image = reinterpret_cast<uptr>(&pool.image);
    const auto native = reinterpret_cast<uptr>(&boot);
    assert(root.initialize(native, pool));
    const auto walk = [&](uptr va) -> u64
    {
        auto* page = table(root.root());
        for (int shift : {39, 30, 21})
        {
            const auto entry = page->entries[(va >> shift) & 511];
            if (!entry)
            {
                return 0;
            }
            assert((entry & 0x87) == 3);
            page = table(entry);
        }
        return page->entries[(va >> 12) & 511];
    };
    constexpr auto high_base = arch::direct_offset<arch::Architecture::x86_64>;
    assert(root.share(native, ro) && !root.share(native, rw));
    assert(walk(high_base + native) == (native | ro));
    assert(!walk(high_base + image) && !walk(high_base) && !walk(0));
    assert(walk(LL_CODE_BASE) == (image | rx));
    assert(table(low.entries[image >> 21])->entries[(image >> 12) & 511] == (image | rx));
    assert(!walk(image) && !walk(native) && !walk(root.root()) && !walk(LL_STACK_BASE - 1) && !walk(LL_STACK_TOP));
    assert((walk(LL_STACK_BASE) & rw) == rw && (walk(LL_SHARED_BASE) & rw) == rw);
    assert(!walk(LL_ARENA_BASE) && !walk(LL_DMA_BASE));
    root.permissions(2, true, true);
    assert(!walk(LL_ARENA_BASE) && walk(LL_ARENA_BASE + LL_PAGE) && walk(LL_DMA_BASE));
    root.permissions(0, true, false);
    assert(!walk(LL_ARENA_BASE + LL_PAGE) && !walk(LL_DMA_BASE));
    assert(!root.map(1) && root.map(0xfe000000) && !root.map(0xfe000000));
    assert(!walk(window) && !walk(0xfe000000) && flushes == 1);
    assert(root.retire() && flushes == 2 && !walk(LL_CODE_BASE) && !high.entries[(window >> 21) & 511]);
    assert(low.entries[image >> 21] == ((image & ~uptr{0x1fffff}) | 0xe3));
}
} // namespace

void network_tests();
void pci_tests();
void graphics_tests();

int main()
{
    static bool refused;
    ok::domain::boot([](std::string_view line) { refused = line == "OK_LIBLINUX refused=unsupported-architecture\n"; });
    assert(refused);
    admission();
    rings();
    failures();
    mappings();
    loop();
    net_pci();
    network_tests();
    pci_tests();
    graphics_tests();
    std::puts(
        "liblinux scope=hosted admission=pass rings=pass ownership=pass block=pass net=pass pci=pass graphics=pass "
        "restart=pass "
        "failures=pass"
    );
}

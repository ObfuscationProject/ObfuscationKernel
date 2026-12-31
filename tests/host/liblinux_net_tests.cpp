#include "arch/aarch64/domain_memory.hpp"
#include "arch/x86_64/domain_memory.hpp"
#include "domain/memory.hpp"
#include "domain/network.hpp"

#include <algorithm>
#include <cassert>
#include <csetjmp>
#include <cstring>
#include <memory>
#include <vector>

using namespace ok;
using namespace ok::domain;

namespace
{
#include "net.inc"

using Packet = std::array<std::byte, LL_FRAME_MAX>;

Packet packet(u8 seed)
{
    Packet data{};
    for (usize i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<std::byte>((i + seed) & 255);
    }
    return data;
}

struct Model
{
    NetStorage* storage{};
    u64 binding{}, mac{0x563412005452}, offered{LL_NET_FEATURES};
    u32 cpu{}, queues{}, resets{}, flushes{}, kicks[2]{};
    bool up{true}, active{}, reset{}, fail_flush{}, reject{};
    Fence result{Fence::drained};

    bool publish(NetStorage& s)
    {
        assert(!storage);
        storage = &s;
        return true;
    }

    bool claim(u64 generation)
    {
        assert(storage && !binding);
        binding = generation;
        return !reject;
    }

    u64 features() const
    {
        return offered;
    }

    bool negotiate(u64 mask) const
    {
        return mask == LL_NET_FEATURES;
    }

    bool bind(u32 q, Queue& queue)
    {
        assert(&queue == &storage->queues[q]);
        queues |= 1u << q;
        return true;
    }

    bool ready()
    {
        active = queues == 3;
        return active;
    }

    u64 config() const
    {
        return mac | (u64{up} << 48);
    }

    void permissions(u32 mask)
    {
        cpu = mask;
    }

    void kick(u32 q)
    {
        assert(active && !(cpu & (1u << (q * LL_NET_COUNT + storage->queues[q].heads[0]))));
        ++kicks[q];
    }

    Fence fence()
    {
        assert(storage && binding && !reset);
        ++resets;
        active = false;
        reset = true;
        return result;
    }

    bool retire()
    {
        assert(reset && !active && storage->wire.header.generation == binding);
        ++flushes;
        cpu = 0;
        return !fail_flush;
    }

    void complete(u32 q, u32 id, u32 length)
    {
        auto& ring = storage->queues[q];
        assert(active && ring.available != ring.consumed);
        ring.used[ring.consumed % LL_NET_COUNT] = {id, length};
        ++ring.consumed;
    }

    void receive(u32 id, u8 seed)
    {
        assert(!(cpu & (1u << id)));
        auto* b = reinterpret_cast<ll_net_buffer*>(storage->buffers[id]);
        assert(storage->queues[0].descriptors[id].address == reinterpret_cast<uptr>(b));
        // Real devices differ in this field.
        b->buffers = id & 1;
        std::memcpy(b->frame, packet(seed).data(), LL_FRAME_MAX);
        complete(0, id, sizeof(*b));
    }
};

enum class Test
{
    traffic,
    descriptor,
    duplicate,
    stale,
    bad_ack,
    used,
    length,
    repeat,
    header,
    timeout,
    hung,
    guard,
    crash,
    reset,
    retire,
    confined,
    features,
    rollback,
    rebound,
    rx_generation,
    wrong_irq,
    sequence,
    flood,
    arp,
    stop_busy,
    late
};

// Static, because the PC translation accepts only memory below the domain's window.
alignas(LL_PAGE) u8 file_backing[(1 + LL_IMAGE_PAGES) * LL_PAGE];
// Two runs swap places: nothing may depend on their order in memory.
constexpr usize heap_runs = LL_HEAP_PAGES / heap_run_pages;
alignas(LL_PAGE) u8 heap_backing[heap_runs][heap_run];

void back(NetStorage& s)
{
    s.program = {.file = file_backing, .capacity = sizeof(file_backing)};
    s.runs = heap_runs;
    s.heap_base = LL_HEAP_BASE;
    for (usize i = 0; i < heap_runs; ++i)
    {
        s.heap[i] = heap_backing[i ^ 1];
    }
}

struct Trial
{
    Supervisor owner{};
    std::unique_ptr<NetStorage> storage = std::make_unique<NetStorage>();
    NetStorage& s = *storage;
    Port port{};
    Model model{};
    std::optional<Network<Model>> service{};
    Test test{};
    u32 waits{};
    u64 now{};
    std::array<u8, sizeof(fixture)> image = std::to_array(fixture);
    std::array<u8, 64> description = std::to_array(manifest);
    Policy policy{.authority = Authority::exact};
    u32 target;

    explicit Trial(u32 machine)
        : target(machine)
    {
        std::memset(file_backing, 0, sizeof(file_backing));
        std::memset(heap_backing, 0, sizeof(heap_backing));
        back(s);
        if (target == LL_AARCH64)
        {
            // Only model AArch64 admission metadata. The hosted C copy runs on the host.
            image[18] = LL_AARCH64;
            description[12] = LL_AARCH64;
            description[24] = 0;
            description[28] = 1;
            description[29] = description[30] = description[31] = 0;
        }
        policy.image = sha256(image);
        policy.manifest = sha256(description);
        if (target == LL_X86_64)
        {
            assert(!std::memcmp(approved_image, policy.image.data(), 32));
            assert(!std::memcmp(approved_manifest, policy.manifest.data(), 32));
        }
    }

    void dispatch()
    {
        auto& worker = *service;
        auto& wire = s.wire;
        auto& request = wire.commands.slot[wire.commands.head % LL_SLOTS];
        const auto op = request.operation;
        if (op == LL_NOTIFY && !request.offset)
        {
            auto& queue = s.region.queue[0];
            if (test == Test::descriptor)
            {
                queue.descriptors[1].address = reinterpret_cast<uptr>(&s.program);
            }
            if (test == Test::duplicate)
            {
                queue.heads[1] = queue.heads[0];
            }
            if (test == Test::stale)
            {
                request.handle -= 1ull << 32;
            }
        }
        if (test == Test::sequence && op == LL_BIND_QUEUE)
        {
            --request.sequence;
        }
        if (test == Test::bad_ack && op == LL_IRQ_ACK)
        {
            ++request.value;
        }
        if (op == LL_WAIT && test == Test::hung)
        {
            for (int i = 0; i < 9; ++i)
            {
                worker.trap(Exit::timer);
                assert(worker.live());
            }
            worker.trap(Exit::timer);
            return;
        }
        if (test == Test::guard && op == LL_WAIT)
        {
            worker.trap(Exit::guard);
            return;
        }
        if (test == Test::flood && op == LL_WAIT)
        {
            for (int i = 0; i < 65; ++i)
            {
                worker.trap(Exit::interrupt);
            }
            return;
        }
        worker.trap(Exit::call);
        if (!worker.waiting())
        {
            return;
        }
        ++waits;
        assert(waits < 260);
        const u64 id = worker.generation();
        if (test == Test::arp)
        {
            using namespace net::wire;
            const Mac peer{2, 0, 0, 0, 0, 1};
            const Ipv4 source{192, 0, 2, 1}, local{192, 0, 2, 2};
            if (waits == 1)
            {
                Packet request{};
                assert(build_ethernet(request, port.config().mac, peer, ethertype_arp, 28));
                assert(build_arp(std::span(request).subspan(14), 1, peer, source, {}, local));
                model.receive(0, 0);
                std::memcpy(s.buffers[0] + 12, request.data(), 42);
                s.queues[0].used[0].length = 54;
                worker.interrupt(id);
            }
            if (waits == 2)
            {
                net::EthernetInterface nic;
                auto link = port.config();
                link.ipv4 = net::Ipv4Configuration{.address = local};
                link.ipv6 = false;
                assert(nic.configure(link));
                Packet bytes{};
                auto read = port.receive(bytes);
                assert(read && read.value() == 42);
                static_cast<void>(nic.receive(std::span(bytes).first(read.value()), 0));
                assert(nic.stats().arp_requests == 1 && nic.control() && port.try_transmit(*nic.control()));
                nic.pop_control();
            }
            if (waits == 3)
            {
                assert(model.kicks[1] == 1);
                const auto reply = ethernet({reinterpret_cast<std::byte*>(s.buffers[8] + 12), 42});
                assert(reply && reply.value().destination == peer && reply.value().source == port.config().mac);
                const auto parsed = arp(reply.value().payload);
                assert(parsed && parsed.value().operation == 2 && parsed.value().target_ip == source);
                model.complete(1, 0, 0);
                worker.interrupt(id);
            }
            worker.resume(now, waits == 4);
            return;
        }
        if (waits == 1)
        {
            assert(port.up() && port.config().mac[0] == 0x52 && model.cpu == 0xff00);
            assert(port.reap(8).value().credit == LL_NET_COUNT);
            assert(!port.receive(std::span<std::byte>{}));
            worker.interrupt(id - 1);
            worker.resume(now, false);
            assert(worker.waiting());
            if (test == Test::wrong_irq)
            {
                worker.interrupt(id + 1);
                worker.resume(now, false);
                assert(worker.waiting());
                worker.resume(now, true);
                return;
            }
            if (test == Test::used || test == Test::length || test == Test::repeat || test == Test::header
                || test == Test::bad_ack || test == Test::rx_generation)
            {
                model.receive(0, 9);
                if (test == Test::used)
                {
                    s.queues[0].used[0].id = LL_NET_COUNT;
                }
                if (test == Test::length)
                {
                    s.queues[0].used[0].length = LL_PAGE;
                }
                if (test == Test::repeat)
                {
                    model.receive(0, 10);
                }
                if (test == Test::header)
                {
                    s.buffers[0][0] = 1;
                }
                worker.interrupt(id);
                worker.resume(now, false);
                return;
            }
            for (u32 i = 0; i < LL_NET_COUNT; ++i)
            {
                assert(port.try_transmit(packet(i)));
            }
            assert(port.try_transmit(packet(0)).code() == StatusCode::would_block);
            assert(!port.reap(0).value().credit);
            worker.resume(now, false);
            return;
        }
        if (test == Test::rx_generation)
        {
            s.region.rx.slots[0].generation = id - 1;
            Packet destination{};
            assert(!port.receive(destination) && port.corrupt());
            worker.resume(now, false);
            return;
        }
        if (waits == 2)
        {
            assert(!model.cpu && model.kicks[1] == 1 && port.pending() == LL_NET_COUNT);
            if (test == Test::stop_busy)
            {
                model.complete(1, 3, 0);
                usize pending = 0;
                assert(port.shutdown_transmit_idle(pending).code() == StatusCode::would_block && pending == 7);
                worker.resume(now + 51ull * LL_TICK_NS, true);
                return;
            }
            if (test == Test::timeout)
            {
                worker.resume(now + 50ull * LL_TICK_NS, false);
                return;
            }
            if (test == Test::late)
            {
                // The worker slept for longer than the watchdog allows, but the device did not.
                assert(owner.attempts == 1);
                for (u32 i = 0; i < LL_NET_COUNT; ++i)
                {
                    model.complete(1, i, 0);
                }
                worker.resume(now += 61'000'000'000, false);
                assert(worker.live() && worker.timers() == 1 && !port.pending() && !owner.attempts);
                std::memcpy(s.region.text, "the last line\n", 14);
                worker.finish(End::fault);
                assert(worker.text() == "the last line");
                return;
            }
            if (test != Test::traffic)
            {
                assert(worker.text().empty());
                worker.finish(End::fault);
                return;
            }
            for (u32 i = 0; i < LL_NET_COUNT; ++i)
            {
                const auto* b = reinterpret_cast<ll_net_buffer*>(s.buffers[i + LL_NET_COUNT]);
                assert(!b->buffers && !b->flags && !std::memcmp(b->frame, packet(i).data(), LL_FRAME_MAX));
                model.complete(1, LL_NET_COUNT - 1 - i, 0);
                model.receive(i, i + 10);
            }
            worker.interrupt(id);
            worker.interrupt(id);
            worker.resume(now, false);
            return;
        }
        if (waits == 3)
        {
            assert(worker.interrupts() == 1 && !port.pending());
            assert(port.reap(0).value().completed == 0);
            const auto first = port.reap(3);
            assert(first && first.value().completed == 3 && first.value().credit == 3);
            assert(port.reap(8).value().completed == 5);
            assert(s.region.link.stats.tx_packets == 8 && s.region.link.stats.tx_busy == 1);
            assert(s.region.link.stats.rx_bytes == 8 * LL_FRAME_MAX);
            model.receive(0, 42);
            worker.resume(now += LL_TICK_NS, false);
            return;
        }
        if (waits == 4)
        {
            assert(worker.timers() == 1 && s.region.link.stats.rx_dropped == 1);
            Packet received{};
            assert(!port.receive(std::span(received).first(13)));
            for (u32 i = 0; i < LL_NET_COUNT; ++i)
            {
                const auto size = port.receive(received);
                assert(size && size.value() == received.size() && received == packet(i + 10));
            }
            assert(!port.receive(received));
            model.up = false;
        }
        if (waits == 5)
        {
            assert(!port.up() && !port.reap(8).value().credit && !port.try_transmit(packet(0)));
            model.up = true;
        }
        if (waits == 6)
        {
            assert(port.up() && port.try_transmit(packet(53)));
        }
        if (waits == 7)
        {
            // Reap the last isolated submission on a timer without an interrupt.
            model.complete(1, 0, 0);
        }
        if (waits == 8)
        {
            assert(port.reap(8).value().completed == 1 && s.region.link.stats.tx_packets == 9);
        }
        worker.resume(now += LL_TICK_NS, waits == 250);
    }

    void run(Test mode, End expected);
};

Trial* current;
std::jmp_buf continuation;
extern "C" void ll_net_entry();

extern "C" ll_exchange* ll_net_wire()
{
    return &current->s.wire;
}

extern "C" ll_net* ll_net_data()
{
    return &current->s.region;
}

extern "C" ll_net_buffer* ll_net_dma(ll_u32 id)
{
    assert(id < 16 && (current->model.cpu & (1u << id)));
    return reinterpret_cast<ll_net_buffer*>(current->s.buffers[id]);
}

extern "C" void ll_net_enter()
{
    current->dispatch();
    if (!current->service->live())
    {
        std::longjmp(continuation, 1);
    }
}

void execute()
{
    if (!setjmp(continuation))
    {
        ll_net_entry();
        assert(false);
    }
}

void Trial::run(Test mode, End expected)
{
    current = this;
    test = mode;
    waits = 0;
    model = {};
    model.fail_flush = mode == Test::retire;
    model.reject = mode == Test::rollback;
    if (mode == Test::features)
    {
        model.offered ^= 1ull << 32;
    }
    if (mode == Test::rebound)
    {
        model.mac ^= 2;
    }
    model.result = mode == Test::reset ? Fence::unsafe : mode == Test::confined ? Fence::confined : Fence::drained;
    auto& worker = service.emplace(owner, s, model, port);
    if (worker.start(image, description, policy, target))
    {
        worker.resume(now, false);
        assert(worker.charged() == NetStorage::pages * LL_PAGE);
        execute();
    }
    current = nullptr;
    assert(worker.end() == expected && !worker.live() && !port.up());
    assert(model.resets == 1 && model.flushes == 1 && !model.cpu && !model.active);
    const bool blocked = expected == End::unsafe || expected == End::quarantined;
    assert(owner.occupied == blocked && owner.blocked == blocked);
    assert(worker.charged() == (blocked ? NetStorage::pages * LL_PAGE : 0));
    if (test == Test::stop_busy)
    {
        assert(port.cancelled() == LL_NET_COUNT - 1);
        usize remaining = 1;
        assert(port.shutdown_transmit_idle(remaining) && !remaining);
    }
    if (blocked || owner.attempts == 4)
    {
        Network next(owner, s, model, port);
        assert(!next.start(image, description, policy, target));
    }
    if (!blocked)
    {
        const auto clean = [](const void* base, usize size)
        {
            const auto* bytes = static_cast<const u8*>(base);
            return std::all_of(bytes, bytes + size, [](u8 b) { return !b; });
        };
        assert(clean(&s, 12 * LL_PAGE) && clean(s.queues, sizeof(s.queues) + sizeof(s.buffers)));
        assert(clean(file_backing, sizeof(file_backing)));
        assert(clean(heap_backing, sizeof(heap_backing)));
        assert(s.program.file == file_backing && !s.program.code && s.heap[1] == heap_backing[0]);
    }
    assert(worker.watchdog_fired() == (mode == Test::hung));
    if (mode == Test::guard)
    {
        assert(worker.guard_fault());
    }
    if (mode == Test::traffic)
    {
        assert(waits == 250 && worker.timers() > 200);
    }
}

// A driver image with each load at its own length, then every field that admission reads, wrong.
void programs()
{
    const auto program = std::make_unique<Program>();
    assert(!admit(*program, fixture, manifest, {Authority::exact, sha256(fixture), sha256(manifest)}, LL_X86_64));
    program->file = file_backing;
    program->capacity = sizeof(file_backing);
    std::array<u8, 64> description = std::to_array(manifest);
    std::vector<u8> file(4 * LL_PAGE + 59, 0xcc);
    const auto put = [&](usize at, u64 value, usize width)
    {
        for (usize i = 0; i < width; ++i)
        {
            file[at + i] = static_cast<u8>(value >> (8 * i));
        }
    };
    const auto admitted = [&](u32 target = LL_X86_64)
    {
        const Policy policy{Authority::exact, sha256(file), sha256(description)};
        return admit(*program, file, description, policy, target).ok();
    };
    std::memcpy(file.data(), fixture, 64);
    std::memset(file.data() + 64, 0, LL_PAGE - 64);
    put(24, LL_IMAGE_BASE + 4999, 8);
    const u64 stored[] = {5000, 1, 60}, size[] = {5000, 1, 3 * LL_PAGE}, start[] = {0, 2 * LL_PAGE, 3 * LL_PAGE};
    for (usize i = 0; i < 3; ++i)
    {
        const usize ph = 64 + 56 * i;
        put(ph, 1, 4);
        put(ph + 4, i == 0 ? 5 : i == 1 ? 4 : 6, 4);
        put(ph + 8, LL_PAGE + start[i], 8);
        put(ph + 16, LL_IMAGE_BASE + start[i], 8);
        put(ph + 24, LL_IMAGE_BASE + start[i], 8);
        put(ph + 32, stored[i], 8);
        put(ph + 40, size[i], 8);
        put(ph + 48, LL_PAGE, 8);
    }
    const auto valid = file;
    std::memset(program->file, 0xee, sizeof(file_backing));
    // The last byte of the data load is missing.
    assert(!admitted());
    file.resize(5 * LL_PAGE, 0xcc);
    const auto good = file;
    assert(!admitted(LL_AARCH64) && !program->code && admitted());
    assert(program->code == 5000 && program->entry == 4999 && program->text == 2 * LL_PAGE);
    assert(program->rodata == 3 * LL_PAGE && program->data == 6 * LL_PAGE);
    const u8* data = program->image() + 3 * LL_PAGE;
    assert(data[59] == 0xcc && data[60] == 0);
    assert(std::all_of(data + 60, program->image() + LL_IMAGE_PAGES * LL_PAGE, [](u8 byte) { return !byte; }));
    // The whole space, and one byte more.
    put(64 + 112 + 40, (LL_IMAGE_PAGES - 3) * LL_PAGE, 8);
    assert(admitted() && program->data == LL_IMAGE_PAGES * LL_PAGE);
    put(64 + 112 + 40, (LL_IMAGE_PAGES - 3) * LL_PAGE + 1, 8);
    assert(!admitted());
    const auto refuse = [&](usize at, u64 value, usize width)
    {
        file = good;
        put(at, value, width);
        assert(!admitted());
    };
    for (const usize at : {0, 4, 5, 6, 8, 16, 18, 20, 32, 48, 52, 54, 56})
    {
        refuse(at, good[at] + 1u, 1);
    }
    refuse(24, LL_IMAGE_BASE - 1, 8);
    refuse(24, LL_IMAGE_BASE + 5000, 8);
    for (usize i = 0; i < 3; ++i)
    {
        const usize ph = 64 + 56 * i;
        refuse(ph, 2, 4);
        refuse(ph + 4, 7, 4);
        for (const usize field : {8, 16, 24})
        {
            refuse(ph + field, ~u64{0} & ~u64{LL_PAGE - 1}, 8);
            refuse(ph + field, LL_IMAGE_BASE + start[i] + LL_PAGE, 8);
        }
        refuse(ph + 32, 0, 8);
        refuse(ph + 32, size[i] + 1, 8);
        refuse(ph + 40, 0, 8);
        refuse(ph + 40, ~u64{0}, 8);
        refuse(ph + 48, 2 * LL_PAGE, 8);
    }
    file = good;
    file.resize(sizeof(file_backing) + 1);
    assert(!admitted());
    file.assign(LL_PAGE, 0);
    assert(!admitted());
    file = good;
    for (usize i = 0; i < 16; ++i)
    {
        ++description[4 * i];
        assert(!admitted());
        --description[4 * i];
    }
    const Policy other{Authority::exact, sha256(valid), sha256(description)};
    assert(!admit(*program, file, description, other, LL_X86_64) && !program->code && admitted());
}

void rings()
{
    ll_frames frames{};
    frames.head = frames.tail = ~u32{2};
    u8 bytes[LL_FRAME_MAX]{};
    assert(ll_frame_put(&frames, 1, bytes, 13) < 0 && ll_frame_put(&frames, 1, bytes, sizeof(bytes) + 1) < 0);
    for (u32 i = 0; i < LL_NET_COUNT; ++i)
    {
        bytes[0] = i;
        assert(ll_frame_put(&frames, 1, bytes, 14) == 1);
    }
    assert(!ll_frame_put(&frames, 1, bytes, 14));
    ll_frame* item{};
    assert(ll_frame_peek(&frames, 2, &item) < 0);
    for (u32 i = 0; i < LL_NET_COUNT; ++i)
    {
        assert(ll_frame_peek(&frames, 1, &item) == 1 && item->data[0] == i);
        ++item->sequence;
        assert(ll_frame_peek(&frames, 1, &item) < 0);
        ll_frame_release(&frames);
    }
    assert(!ll_frame_peek(&frames, 1, &item));
    frames.tail += LL_NET_COUNT + 1;
    assert(ll_frame_peek(&frames, 1, &item) < 0 && ll_frame_put(&frames, 1, bytes, 14) < 0);
}

// A domain takes all of its memory or none, and leaves it behind only when a device may still write.
void provision()
{
    constexpr usize spare = 256, enough = NetStorage::pages + spare;
    alignas(LL_PAGE) static u8 ram[(enough + 1) * LL_PAGE];
    alignas(8) static std::byte metadata[memory::FrameAllocator::metadata_bytes_for(enough + 1, 1)];
    for (const usize pages : {enough - 1, enough, enough + 1})
    {
        std::memset(ram, 0xee, sizeof(ram));
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), pages * LL_PAGE, memory::RegionType::usable};
        for (const bool leave : {false, true})
        {
            memory::FrameAllocator frames;
            assert(frames.initialize({&region, 1}, LL_PAGE, metadata));
            {
                domain::Memory<NetStorage> memory(frames, LL_HEAP_PAGES);
                auto* s = memory.storage();
                assert((s != nullptr) == (pages >= enough));
                if (s)
                {
                    assert(frames.used_frames() == NetStorage::pages && !s->program.file[LL_PAGE]);
                    auto* const last = s->heap[heap_runs - 1];
                    s->program.file[7] = last[heap_run - 1] = s->stack[5] = 1;
                    s->program.code = 9;
                    auto* const file = s->program.file;
                    s->clear();
                    assert(!file[7] && s->program.file == file && !s->program.code && !s->stack[5]);
                    assert(!last[heap_run - 1] && s->heap_pages() == LL_HEAP_PAGES && s->heap[heap_runs - 1] == last);
                    // What a generation takes for itself goes back alone.
                    if (pages > enough)
                    {
                        assert(!memory.take(2) && !memory.take(1, reinterpret_cast<uptr>(ram)));
                        assert(memory.take(1) && !memory.take(1));
                        memory.trim();
                        auto* extra = memory.take(1);
                        assert(extra && !extra[0]);
                        memory.give(extra);
                        assert(frames.used_frames() == NetStorage::pages && !file[LL_PAGE]);
                    }
                    if (leave)
                    {
                        memory.abandon();
                    }
                }
            }
            assert(frames.used_frames() == (leave && pages >= enough ? NetStorage::pages : 0));
        }
    }
}

void mappings()
{
    static NetStorage s{};
    back(s);
    static arm::Translation table{};
    s.program.text = LL_PAGE;
    s.program.rodata = 2 * LL_PAGE;
    s.program.data = 4 * LL_PAGE;
    // Backing, arm access and PC access of the pages around each load's border.
    const u8* image = s.program.image();

    const struct
    {
        uptr va;
        const u8* page;
        u64 arm, pc;
    } layout[] = {
        {LL_IMAGE_BASE, image, arm::Translation::rx, x86::rx},
        {LL_IMAGE_BASE + LL_PAGE, image + LL_PAGE, arm::Translation::ro, x86::ro},
        {LL_IMAGE_BASE + 2 * LL_PAGE, image + 2 * LL_PAGE, arm::Translation::rw, x86::rw},
        {LL_IMAGE_BASE + 3 * LL_PAGE, image + 3 * LL_PAGE, arm::Translation::rw, x86::rw},
        {LL_IMAGE_BASE + 4 * LL_PAGE, nullptr, 0, 0},
        {LL_HEAP_BASE - LL_PAGE, nullptr, 0, 0},
        {LL_HEAP_BASE, heap_backing[1], arm::Translation::rw, x86::rw},
        {LL_HEAP_BASE + heap_run, heap_backing[0], arm::Translation::rw, x86::rw},
        {LL_HEAP_BASE + (LL_HEAP_PAGES - 1) * LL_PAGE,
         heap_backing[heap_runs - 2] + heap_run - LL_PAGE,
         arm::Translation::rw,
         x86::rw},
    };

    assert(table.initialize(s, 0x40080000 + 0x200000, 0x41000000));
    auto& entries = table.leaves[0].entries;
    assert(!table.root.entries[0] && !table.root.entries[2]);
    for (const auto& page : layout)
    {
        assert(entries[(page.va - LL_CODE_BASE) / LL_PAGE] == (reinterpret_cast<uptr>(page.page) | page.arm));
    }
    assert(arm::Translation::ro != arm::Translation::rw && !(arm::Translation::rw & 128));
    assert(!entries[(LL_STACK_BASE - LL_CODE_BASE) / LL_PAGE - 1]);
    assert(!entries[(LL_NET_DMA - LL_CODE_BASE) / LL_PAGE]);
    table.permissions(s, 2);
    assert(
        entries[(LL_NET_DMA - LL_CODE_BASE) / LL_PAGE + 1]
        == (reinterpret_cast<uptr>(s.buffers[1]) | arm::Translation::rw)
    );
    table.permissions(s, 0);
    assert(!entries[(LL_NET_DMA - LL_CODE_BASE) / LL_PAGE + 1]);
    assert(!table.map(LL_IMAGE_BASE, LL_PAGE, 0));
    static x86::Translation<+[] {}> root;
    static Table boot, level, low, high;
    boot.entries[511] = reinterpret_cast<uptr>(&level) | 3;
    level.entries[510] = reinterpret_cast<uptr>(&low) | 3;
    level.entries[511] = reinterpret_cast<uptr>(&high) | 3;
    assert(root.initialize(reinterpret_cast<uptr>(&boot), s));
    const auto walk = [&](uptr va)
    {
        auto* page = x86::table(root.root());
        for (int shift : {39, 30, 21})
        {
            page = x86::table(page->entries[(va >> shift) & 511]);
        }
        return page->entries[(va >> 12) & 511];
    };
    for (const auto& page : layout)
    {
        assert(walk(page.va) == (reinterpret_cast<uptr>(page.page) | page.pc));
    }
    assert(walk(LL_NET_BASE) == (reinterpret_cast<uptr>(&s.region) | x86::rw));
    root.permissions(2);
    assert(!walk(LL_NET_DMA) && walk(LL_NET_DMA + LL_PAGE) == (reinterpret_cast<uptr>(s.buffers[1]) | x86::rw));
    root.permissions(0);
    assert(!walk(LL_NET_DMA + LL_PAGE) && root.retire());
    // A raw worker address lies beyond the native RAM aperture.
    s.heap[heap_runs - 1] = reinterpret_cast<u8*>(uptr{LL_CODE_BASE});
    assert(!root.initialize(reinterpret_cast<uptr>(&boot), s));
}
} // namespace

void network_tests()
{
    programs();
    rings();
    provision();
    mappings();
    for (const auto target : {LL_X86_64, LL_AARCH64})
    {
        for (Test test :
             {Test::descriptor,
              Test::duplicate,
              Test::bad_ack,
              Test::used,
              Test::length,
              Test::repeat,
              Test::sequence,
              Test::rx_generation})
        {
            Trial(target).run(test, End::protocol);
        }
        Trial(target).run(Test::arp, End::stopped);
        Trial(target).run(Test::stop_busy, End::stopped);
        Trial(target).run(Test::late, End::fault);
        Trial(target).run(Test::features, End::fault);
        Trial(target).run(Test::rollback, End::refused);
        Trial(target).run(Test::reset, End::unsafe);
        Trial(target).run(Test::confined, End::quarantined);
        Trial(target).run(Test::retire, End::unsafe);
        Trial(target).run(Test::timeout, End::timeout);
        Trial(target).run(Test::flood, End::timeout);
        Trial(target).run(Test::header, End::fault);
        Trial(target).run(Test::wrong_irq, End::stopped);
        Trial reboot(target);
        assert(!admit(
            reboot.s.program,
            reboot.image,
            reboot.description,
            reboot.policy,
            target == LL_X86_64 ? LL_AARCH64 : LL_X86_64
        ));
        reboot.run(Test::hung, End::timeout);
        reboot.run(Test::guard, End::fault);
        reboot.run(Test::crash, End::fault);
        assert(reboot.port.cancelled() == LL_NET_COUNT);
        reboot.run(Test::traffic, End::stopped);
        Trial stale(target);
        stale.run(Test::crash, End::fault);
        stale.run(Test::stale, End::protocol);
        stale.run(Test::rebound, End::protocol);
    }
}

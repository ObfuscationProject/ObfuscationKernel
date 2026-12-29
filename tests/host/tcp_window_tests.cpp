#include "net_cost.hpp"

// The counters must be visible when the transport templates are defined.
#include <ok/net/tcp_endpoints.hpp>
#include "tcp_test_storage.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

using namespace ok;
using namespace ok::net::tcp;
using namespace ok::net::wire;
using ok::net::IpAddress;

namespace
{
usize checks{};
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            std::fprintf(stderr, "TCP_WINDOW_FAIL line=%d check=%zu: %s\n", __LINE__, checks, #condition);             \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr Endpoint left{{10, 0, 0, 2}, 32001}, right{{10, 0, 0, 3}, 8080};
const Endpoint left6{IpAddress{Ipv6{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}}, 32001};
const Endpoint right6{IpAddress{Ipv6{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3}}, 8080};

struct Packet
{
    std::array<std::byte, 1500> bytes{};
    usize length{};

    Bytes view() const
    {
        return {bytes.data(), length};
    }

    Tcp parsed() const
    {
        auto ip = ipv4(view());
        CHECK(ip);
        auto p = tcp(ip.value());
        CHECK(p);
        return p.value();
    }
};

Packet peer(TcpFields fields, Bytes payload = {}, Bytes options = {})
{
    Packet p;
    fields.source_port = right.port;
    fields.destination_port = left.port;
    auto n = build_tcp(p.bytes, right.address.ipv4(), left.address.ipv4(), 10, 64, fields, options, payload);
    CHECK(n);
    p.length = n.value();
    return p;
}

template <class C>
std::optional<Packet> next(C& c, u64 now)
{
    Packet p;
    auto n = c.prepare(p.bytes, now);
    CHECK(n);
    if (!n.value())
    {
        return {};
    }
    p.length = n.value()->length;
    CHECK(c.complete_transmit(n.value()->token, true, now));
    return p;
}

template <class C>
Packet take(C& c, u64 now)
{
    auto p = next(c, now);
    CHECK(p);
    return *p;
}

// Parsed views borrow the packet; kept packets outlive every check.
std::deque<Packet> kept;

Tcp seen(const Packet& p)
{
    kept.push_back(p);
    return kept.back().parsed();
}

template <class C>
void input(C& c, const Packet& p, u64 now)
{
    CHECK(c.receive(p.view(), now));
}

using Big = Connection<16384, 4096, 536>;
constexpr u32 iss = 1000, irs = 5000;

// Established with the peer advertising `window` and no MSS option (536).
template <class C>
void establish(C& c, u16 window = 60000)
{
    CHECK(c.active_open(left, right, iss, 0));
    take(c, 0);
    input(c, peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, window}), 100);
    CHECK(seen(take(c, 100)).fields.flags == tcp_ack);
}

std::vector<std::byte> pattern(usize size, u32 seed = 1)
{
    std::vector<std::byte> out(size);
    for (auto& b : out)
    {
        seed = seed * 1103515245u + 12345u;
        b = std::byte{static_cast<u8>(seed >> 16)};
    }
    return out;
}

Packet ack(u32 value, u16 window = 60000)
{
    return peer({0, 0, irs + 1, value, tcp_ack, window});
}

// Every segment the connection is willing to send now.
template <class C>
std::vector<Tcp> burst(C& c, u64 now, std::deque<Packet>& store)
{
    std::vector<Tcp> out;
    while (auto p = next(c, now))
    {
        store.push_back(*p);
        out.push_back(store.back().parsed());
    }
    return out;
}

void scaled_windows()
{
    constexpr std::array scale{std::byte{3}, std::byte{3}, std::byte{15}};
    using Wide = Connection<4096, 131072, 536>;
    Wide active;
    CHECK(active.active_open(left, right, iss, 0));
    auto syn = seen(take(active, 0));
    CHECK(syn.fields.window == 65535 && syn.options.size() == 12);
    CHECK(byte(syn.options, 7) == 3 && byte(syn.options, 9) == 4);
    auto retry = seen(take(active, 1000));
    CHECK(retry.fields.window == 65535 && std::equal(syn.options.begin(), syn.options.end(), retry.options.begin()));
    input(active, peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, 321}, {}, scale), 1001);
    CHECK(active.snapshot().peer_window == 321);
    auto final = seen(take(active, 1001));
    CHECK(final.fields.window == 8192 && final.options.empty());
    input(active, ack(iss + 1, 65535), 1002);
    CHECK(active.snapshot().peer_window == (65535u << 14));
    input(active, ack(iss + 1, 0), 1003);
    CHECK(!active.snapshot().peer_window);
    CHECK(active.write(pattern(1)) && !next(active, 1003));
    auto probe = seen(take(active, active.snapshot().retransmit_deadline));
    CHECK(probe.payload.size() == 1 && probe.fields.window == 8192);

    Wide passive;
    CHECK(passive.passive_open(left, iss, 0));
    constexpr std::array zero_shift{std::byte{3}, std::byte{3}, std::byte{0}};
    input(passive, peer({0, 0, irs, 0, tcp_syn, 4096}, {}, zero_shift), 0);
    auto response = seen(take(passive, 0));
    CHECK(response.fields.window == 65535 && response.options.size() == 8);
    CHECK(byte(response.options, 5) == 3 && byte(response.options, 7) == 4);
    input(passive, ack(iss + 1, 300), 10);
    CHECK(passive.snapshot().peer_window == 300 && passive.snapshot().receive_window == 131072);
    input(passive, peer({0, 0, irs, iss + 1, tcp_ack, 300}), 10);
    CHECK(seen(take(passive, 10)).fields.window == 8192);
    input(passive, peer({0, 0, irs + 1, iss + 1, tcp_ack, 300}, pattern(1), scale), 11);
    CHECK(seen(take(passive, 11)).fields.window == 8191 && passive.snapshot().peer_window == 300);
    // A rounded-down ACK still admits the final byte of the previous offer.
    input(passive, peer({0, 0, irs + 2, iss + 1, tcp_ack, 300}, pattern(15)), 12);
    CHECK(seen(take(passive, 12)).fields.window == 8191);
    input(passive, peer({0, 0, irs + 17, iss + 1, tcp_ack, 300}, pattern(1)), 13);
    CHECK(seen(take(passive, 13)).fields.window == 8190);
    input(passive, peer({0, 0, irs + 131072, iss + 1, tcp_ack, 300}, pattern(1)), 14);
    CHECK(passive.snapshot().out_of_order == 1);

    Wide plain;
    CHECK(plain.passive_open(left, iss, 0));
    input(plain, peer({0, 0, irs, 0, tcp_syn, 60000}), 0);
    auto legacy = seen(take(plain, 0));
    CHECK(legacy.options.size() == 4 && legacy.fields.window == 65535);
    input(plain, ack(iss + 1), 1);
    input(plain, peer({0, 0, irs + 8, iss + 1, tcp_ack, 60000}, pattern(1), scale), 2);
    auto unscaled = seen(take(plain, 2));
    CHECK(unscaled.options.empty() && unscaled.fields.window == 65535 && plain.snapshot().peer_window == 60000);
}

constexpr std::array sack_permitted{std::byte{4}, std::byte{2}};

void sack_reports()
{
    constexpr u32 base = 0xffffff00;
    Connection<8192, 8192, 1460> c;
    CHECK(c.passive_open(left, iss, 0));
    input(c, peer({0, 0, base - 1, 0, tcp_syn, 8192}, {}, sack_permitted), 0);
    auto response = seen(take(c, 0));
    CHECK(response.options.size() == 8 && byte(response.options, 4) == 4 && byte(response.options, 5) == 2);
    const auto data = pattern(10000);
    const auto push = [&](u32 offset, usize length)
    { input(c, peer({0, 0, base + offset, iss + 1, tcp_ack, 8192}, Bytes{data}.subspan(offset, length)), 1); };
    push(0, 0);
    for (u32 offset : {200, 500, 800, 1100, 1400, 500})
    {
        push(offset, 100);
        const auto report = seen(take(c, 1));
        CHECK(report.fields.acknowledgment == base && byte(report.options, 2) == 5);
        CHECK(tcp_detail::be32(report.options, 4) == base + offset);
        CHECK(tcp_detail::be32(report.options, 8) == base + offset + 100);
    }
    CHECK(c.snapshot().out_of_order == 500 && !c.snapshot().receive_buffered);
    push(300, 200);
    const auto merged = seen(take(c, 1));
    CHECK(merged.options.size() == 36 && byte(merged.options, 3) == 34);
    CHECK(tcp_detail::be32(merged.options, 4) == base + 200 && tcp_detail::be32(merged.options, 8) == base + 600);
    CHECK(c.snapshot().out_of_order == 700);
    push(8150, 100);
    CHECK(c.snapshot().out_of_order == 742);
    CHECK(c.write(data).value() == 8192);
    const auto combined = seen(take(c, 1));
    CHECK(combined.options.size() == 36 && combined.payload.size() == 500);
    CHECK(tcp_detail::be32(combined.options, 8) == base + 8192);
    for (u32 at = 0; at < 8192; at += 1024)
    {
        push(at, 1024);
    }
    CHECK(!c.snapshot().out_of_order && c.snapshot().receive_buffered == 8192);
    CHECK(seen(take(c, 1)).options.empty());
    std::array<std::byte, 8192> result{};
    CHECK(c.read(result).value() == result.size() && std::equal(result.begin(), result.end(), data.begin()));
}

void selective_recovery()
{
    constexpr u32 base = 0xffffff00;
    for (bool timeout : {false, true})
    {
        Connection<4096, 4096, 100> c;
        CHECK(c.active_open(left, right, base - 401, 0));
        take(c, 0);
        input(c, peer({0, 0, irs, base - 400, tcp_syn | tcp_ack, 5000}, {}, sack_permitted), 1);
        take(c, 1);
        const auto data = pattern(1200);
        CHECK(c.write(data).value() == data.size());
        std::deque<Packet> packets;
        CHECK(burst(c, 1, packets).size() == 4);
        for (u32 i : {3, 2, 1, 0})
        {
            input(c, ack(base - 100 * i, 5000), 2);
        }
        CHECK(burst(c, 2, packets).size() == 8);
        std::array<std::byte, 18> blocks{std::byte{5}, std::byte{18}};
        auto set = [&](usize i, u32 start, u32 end)
        {
            tcp_detail::be32(blocks, 2 + i * 8, base + start);
            tcp_detail::be32(blocks, 6 + i * 8, base + end);
        };
        const auto report = [&] { input(c, peer({0, 0, irs + 1, base, tcp_ack, 4500}, {}, blocks), 3); };
        set(0, 100, 200);
        set(1, 300, 801);
        for (usize i = 0; i < 4; ++i)
        {
            report();
        }
        CHECK(!c.snapshot().recovering && c.snapshot().duplicate_acks == 1 && !next(c, 3));
        set(1, 300, 800);
        report();
        CHECK(c.snapshot().recovering && c.snapshot().send_buffered == 800);
        Packet refused;
        auto offer = c.prepare(refused.bytes, 3);
        CHECK(offer && offer.value() && c.complete_transmit(offer.value()->token, false, 3));
        for (u32 hole : {0, 200})
        {
            auto retry = seen(take(c, 3));
            CHECK(retry.fields.sequence == base + hole && retry.payload.size() == 100);
            CHECK(std::equal(retry.payload.begin(), retry.payload.end(), data.begin() + 400 + hole));
        }
        CHECK(!next(c, 3) && c.snapshot().in_flight == 800);
        CHECK(c.snapshot().retransmit_deadline == 3 + c.snapshot().rto_ms);
        if (timeout)
        {
            const auto deadline = c.snapshot().retransmit_deadline;
            CHECK(seen(take(c, deadline)).fields.sequence == base);
            input(c, ack(base + 100, 4500), deadline + 1);
            CHECK(seen(take(c, deadline + 1)).fields.sequence == base + 100);
        }
        else
        {
            input(c, ack(base + 200, 4500), 4);
            CHECK(!next(c, 4) && c.snapshot().send_buffered == 600);
            input(c, ack(base + 800, 4500), 5);
            CHECK(!c.snapshot().recovering && !c.snapshot().flight && !c.snapshot().send_buffered);
            // The first byte after the recovery point can also be lost.
            CHECK(c.write(pattern(400)));
            CHECK(burst(c, 6, packets).size() == 2);
            for (u32 i = 1; i <= 3; ++i)
            {
                set(0, 900, 900 + 20 * i);
                set(1, 900, 900 + 20 * i);
                input(c, peer({0, 0, irs + 1, base + 800, tcp_ack, 4500}, {}, blocks), 7);
            }
            CHECK(c.snapshot().recovering && seen(take(c, 7)).fields.sequence == base + 800);
        }
    }
}

void missing_mtu_feedback()
{
    Connection<4096, 4096, 1460> c;
    CHECK(c.active_open(left, right, iss, 0));
    take(c, 0);
    constexpr std::array offer{std::byte{2}, std::byte{4}, std::byte{5}, std::byte{180}};
    input(c, peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, 60000}, {}, offer), 1);
    take(c, 1);
    const auto data = pattern(3000);
    CHECK(c.write(data));
    CHECK(seen(take(c, 2)).payload.size() == 1460);
    CHECK(seen(take(c, 1002)).payload.size() == 1460);
    CHECK(!next(c, 3001));
    Packet refused;
    auto plan = c.prepare(refused.bytes, 3002);
    CHECK(plan && plan.value() && c.complete_transmit(plan.value()->token, false, 3002));
    CHECK(c.snapshot().send_mss == 1460 && c.snapshot().retransmissions == 1);
    auto small = seen(take(c, 3002));
    CHECK(small.fields.sequence == iss + 1 && small.payload.size() == 536 && c.snapshot().send_mss == 536);
    CHECK(std::equal(small.payload.begin(), small.payload.end(), data.begin()));
    input(c, ack(iss + 537), 3003);
    auto rest = seen(take(c, 3003));
    CHECK(rest.fields.sequence == iss + 537 && rest.payload.size() == 536);
    CHECK(std::equal(rest.payload.begin(), rest.payload.end(), data.begin() + 536));
}

void minimum_mss()
{
    for (u16 offered : {1, 87, 88, 89})
    {
        Connection<16384, 4096, 1460> c;
        CHECK(c.active_open(left, right, iss, 0));
        take(c, 0);
        const std::array option{std::byte{2}, std::byte{4}, std::byte{}, static_cast<std::byte>(offered)};
        input(c, peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, 60000}, {}, option), 1);
        take(c, 1);
        const auto expected = std::max<u16>(88, offered);
        CHECK(c.snapshot().peer_mss == expected && c.write(pattern(4096)));
        CHECK(seen(take(c, 2)).payload.size() == expected);
        CHECK(c.icmp_error({IcmpErrorKind::mtu, false, 41}, iss + 1, 3).value());
        CHECK(seen(take(c, c.snapshot().retransmit_deadline)).payload.size() == expected);
    }
}

struct CountedStorage : HostedTcpStorage::Allocator
{
    usize calls{}, live{}, fail{}, largest{buffer_limit};

    Result<void*> allocate(usize size, memory::ChargeAccount& account)
    {
        if (++calls == fail || size > largest)
        {
            return Status::no_memory();
        }
        auto block = HostedTcpStorage::Allocator::allocate(size, account);
        live += block ? size : 0;
        return block;
    }

    Status release(void* ptr, usize size, memory::ChargeAccount& account)
    {
        live -= size;
        return HostedTcpStorage::Allocator::release(ptr, size, account);
    }
};

using Table = ok::net::NativeTcpStreamService::Table;
constexpr usize core_bytes = sizeof(Connection<Table::send_bytes, Table::receive_bytes, 1460, NewReno, true>);

Tcp transmit(Table& table)
{
    Packet p;
    auto plan = table.prepare(p.bytes, table.now());
    CHECK(plan && plan.value());
    p.length = plan.value()->length;
    CHECK(table.complete(plan.value()->ticket, true, table.now()));
    return seen(p);
}

IngressResult deliver(Table& table, const Packet& p)
{
    auto source = [](Endpoint, Endpoint) -> Result<u32> { return iss; };
    auto result = table.ingest(p.view(), table.now(), source);
    CHECK(result && result.value().matched);
    return result.value();
}

void half_open()
{
    CountedStorage storage;
    Table table{{95}};
    CHECK(table.attach_storage(storage));
    const auto listener = table.listen(left, 64, 42, false, {buffer_limit, buffer_limit});
    CHECK(listener);
    constexpr std::array scale{std::byte{3}, std::byte{3}, std::byte{5}};
    for (u16 i = 0; i < 5; ++i)
    {
        Packet p;
        p.length = build_tcp(
                       p.bytes,
                       right.address.ipv4(),
                       left.address.ipv4(),
                       1,
                       64,
                       {static_cast<u16>(right.port + i), left.port, irs, 0, tcp_syn, 1000},
                       scale,
                       {}
        )
                       .value();
        CHECK(deliver(table, p).allocated);
        const auto reply = transmit(table);
        CHECK(reply.fields.window == buffer_page && byte(reply.options, 7) == 4);
    }
    CHECK(storage.live == 5 * (core_bytes + 2 * buffer_page));
    CHECK(table.connect({left.address, 32002}, right, 2, 0, 42));
    CHECK(table.set_buffer(listener.value(), false, 4096));
    const auto before = storage.live;
    const auto data = pattern(1000);
    const auto final = peer({0, 0, irs + 1, iss + 1, tcp_ack, 500}, data);
    storage.fail = storage.calls + 2;
    CHECK(deliver(table, final).dropped && storage.live == before);
    CHECK(!table.accept(listener.value()));
    CHECK(!deliver(table, final).dropped);
    auto child = table.accept(listener.value());
    CHECK(child);
    const auto state = table.state(child.value()).value().transport;
    CHECK(state.send_capacity == buffer_limit && state.receive_capacity == buffer_limit);
    std::array<std::byte, 1000> out{};
    CHECK(table.read(child.value(), out).value() == data.size() && std::equal(out.begin(), out.end(), data.begin()));
}

void listener_buffers()
{
    using namespace ok::net;
    NativeTcpStreamService service{TableIdentity{94}};
    HostedTcpStorage storage{service};
    auto& table = service.endpoints();
    auto create = [&](u32 uid)
    {
        auto stream = service.open(Family::ipv4, uid);
        CHECK(stream);
        TcpSocketOptions options{};
        options.reuse_port = options.keep_alive = true;
        CHECK(service.set_options(stream.value(), options));
        return stream.value();
    };
    const auto first = create(8), second = create(8);
    CHECK(service.bind(first, left) && service.bind(second, left));
    CHECK(!service.bind(create(9), left));
    CHECK(service.set_buffer(first, false, 4096));
    CHECK(service.listen(first, 3) && service.listen(second, 3));
    CHECK(service.set_buffer(second, false, 131072));
    CHECK(service.set_buffer(second, true, 32768));
    const auto source = [](Endpoint, Endpoint) -> Result<u32> { return 4000; };
    for (u16 i = 0; i < 3; ++i)
    {
        const u16 port = right.port + i;
        const auto deliver = [&](u8 flags, Bytes options)
        {
            Packet p;
            auto n = build_tcp(
                p.bytes,
                right.address.ipv4(),
                left.address.ipv4(),
                10,
                64,
                {port, left.port, flags == tcp_syn ? 500u : 501u, flags == tcp_syn ? 0u : 4001u, flags, 1234},
                options,
                {}
            );
            CHECK(n);
            p.length = n.value();
            auto result = table.ingest(p.view(), 1, source);
            CHECK(result && result.value().matched && !result.value().dropped);
            return result.value().allocated;
        };
        constexpr std::array extensions{std::byte{3}, std::byte{3}, std::byte{7}, std::byte{4}, std::byte{2}};
        CHECK(deliver(tcp_syn, extensions));
        Packet p;
        auto plan = table.prepare(p.bytes, 1);
        CHECK(plan && plan.value());
        p.length = plan.value()->length;
        CHECK(table.complete(plan.value()->ticket, true, 1));
        auto reply = p.parsed();
        CHECK(reply.fields.destination_port == port && reply.options.size() == 12);
        CHECK(byte(reply.options, 9) == (i == 1 ? 4 : 0));
        CHECK(reply.fields.window == buffer_page);
        CHECK(!deliver(tcp_ack, {}));
        if (!i)
        {
            CHECK(service.set_buffer(first, false, 8192));
        }
    }
    CHECK(service.readiness(first).value().accept_count == 2 && service.readiness(second).value().accept_count == 1);
    for (u16 i = 0; i < 3; ++i)
    {
        auto child = service.accept(i == 1 ? second : first);
        CHECK(child && service.snapshot(child.value()).value().options.keep_alive);
        CHECK(service.buffer_size(child.value(), false).value() == (i == 1 ? 131072u : i == 0 ? 4096u : 8192u));
        CHECK(service.buffer_size(child.value(), true).value() == (i == 1 ? 32768u : 16384u));
        const auto endpoint = *service.snapshot(child.value()).value().endpoint;
        CHECK(table.state(endpoint).value().transport.peer_window == 1234u << 7);
    }
}

void buffer_pressure()
{
    CountedStorage storage;
    storage.fail = 3;

    {
        ok::net::NativeTcpStreamService service{TableIdentity{84}};
        auto& table = service.endpoints();
        CHECK(table.attach_storage(storage));
        auto socket = service.open(ok::net::Family::ipv4, 123);
        CHECK(socket && service.bind(socket.value(), left));
        const auto stream = socket.value();
        CHECK(!service.connect(stream, right, iss, 0));
        CHECK(!storage.live && !table.pools().connections);
        CHECK(service.connect(stream, right, iss, 0));
        const auto handle = *service.snapshot(stream).value().endpoint;
        auto state = [&] { return table.state(handle).value().transport; };
        auto send = [&]
        {
            Packet p;
            auto plan = table.prepare(p.bytes, table.now());
            CHECK(plan && plan.value());
            p.length = plan.value()->length;
            CHECK(table.complete(plan.value()->ticket, true, table.now()));
            return seen(p);
        };
        auto receive = [&](const Packet& p)
        {
            auto source = [](Endpoint, Endpoint) -> Result<u32> { return 700; };
            auto result = table.ingest(p.view(), table.now() + 1, source);
            CHECK(result && result.value().matched && !result.value().dropped);
        };
        CHECK(send().fields.window == 16384);
        const std::array extensions{
            std::byte{2},
            std::byte{4},
            std::byte{5},
            std::byte{180},
            std::byte{3},
            std::byte{3},
            std::byte{5},
            std::byte{4},
            std::byte{2}
        };
        receive(peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, 6000}, {}, extensions));
        CHECK(send().fields.window == 1024 && state().peer_window == 6000);
        const auto data = pattern(32768);
        CHECK(service.write(stream, data).value() == 16384);
        for (usize i = 0; i < 3; ++i)
        {
            CHECK(send().payload.size() == 1460);
        }
        receive(ack(iss + 1 + 4380, 65535));
        CHECK(send().payload.size() == 1460 && send().payload.size() == 1460);
        receive(ack(iss + 1 + 7300, 65535));
        CHECK(send().payload.size() == 1460);
        const auto initial = storage.live;
        storage.fail = storage.calls + 1;
        receive(ack(iss + 1 + 8760, 65535));
        CHECK(storage.calls == storage.fail && storage.live == initial && state().send_capacity == 16384);
        CHECK(state().peer_window == 2097120 && service.readiness(stream).value().writable_bytes == 8760);
        CHECK(service.write(stream, Bytes{data}.subspan(16384)).value() == 8760);
        CHECK(!service.set_buffer(stream, true, 4096));
        storage.fail = storage.calls + 1;
        CHECK(!service.set_buffer(stream, true, 65536));
        CHECK(storage.live == initial && state().send_capacity == 16384);
        CHECK(service.set_buffer(stream, true, 65536));
        CHECK(service.buffer_size(stream, true).value() == 65536);
        for (usize offset = 8760; offset < 16384 + 8760;)
        {
            auto packet = send();
            CHECK(packet.fields.sequence == iss + 1 + offset);
            CHECK(std::equal(packet.payload.begin(), packet.payload.end(), data.begin() + offset));
            offset += packet.payload.size();
            receive(ack(iss + 1 + offset));
        }
        receive(ack(iss + 1 + 16384 + 8760));
        CHECK(service.set_buffer(stream, true, 1));
        CHECK(service.readiness(stream).value().writable_bytes == 4096);
        const auto push = [&](u32 offset, usize length)
        {
            receive(peer(
                {0, 0, irs + 1 + offset, iss + 1 + 16384 + 8760, tcp_ack, 2000},
                Bytes{data}.subspan(offset, length)
            ));
        };
        for (u32 i = 0; i < 10; ++i)
        {
            push(i * 1100, 1100);
        }
        send();
        std::array<std::byte, 17000> out{};
        storage.fail = storage.calls + 1;
        CHECK(service.read(stream, std::span{out}.first(10000)).value() == 10000);
        CHECK(storage.calls == storage.fail && state().receive_capacity == 16384);
        send();
        push(16000, 1000);
        CHECK(state().out_of_order == 1000 && state().receive_buffered == 1000);
        storage.fail = storage.calls + 1;
        CHECK(!service.set_buffer(stream, false, 131072));
        CHECK(state().receive_capacity == 16384 && !service.set_buffer(stream, false, 4096));
        CHECK(service.set_buffer(stream, false, 131072));
        auto report = send();
        CHECK(report.fields.window == (131072 - 1000) / 16 && tcp_detail::be32(report.options, 4) == irs + 16001);
        for (u32 offset = 11000; offset < 16000; offset += 1250)
        {
            push(offset, 1250);
        }
        CHECK(state().out_of_order == 0 && state().receive_buffered == 7000);
        CHECK(service.read(stream, std::span{out}.subspan(10000)).value() == 7000);
        CHECK(std::equal(out.begin(), out.end(), data.begin()));
    }
    CHECK(!storage.live);

    // A refused UID cannot take an orphan. Its trimmed rings are reusable.
    {
        EndpointTable<3, 1, 1, 4096, 4096, 536, 0> table{{85}};
        CHECK(table.attach_storage(storage));
        constexpr BufferSizes large{buffer_limit, buffer_limit};
        auto original = table.connect(left, right, iss, 0, 7, large);
        CHECK(original);
        const auto transmit = [&]
        {
            Packet p;
            auto plan = table.prepare(p.bytes, table.now());
            CHECK(plan && plan.value() && table.complete(plan.value()->ticket, true, table.now()));
        };
        auto source = [](Endpoint, Endpoint) -> Result<u32> { return 700; };
        transmit();
        CHECK(table.ingest(peer({0, 0, irs, iss + 1, tcp_syn | tcp_ack, 4096}).view(), 1, source));
        transmit();
        CHECK(table.release(original.value(), 2));
        transmit();
        CHECK(table.ingest(ack(iss + 2).view(), 3, source));
        CHECK(table.pools().retiring == 1);
        const auto original_bytes = storage.live;
        CHECK(original_bytes < 3 * buffer_page);
        CHECK(table.connect({left.address, 32002}, right, iss, 3, 8, large));
        CHECK(table.connect({left.address, 32003}, right, iss, 3, 8));
        const Endpoint other{left.address, 32004};
        const auto charged = storage.live;
        CHECK(!table.connect(other, right, iss, 3, 8, large));
        const auto calls = storage.calls;
        CHECK(storage.live == charged);
        CHECK(table.pools().retiring == 1 && table.local_reserved(left).value());
        auto reused = table.connect(other, right, iss, 3, 9);
        CHECK(reused && reused.value().generation != original.value().generation);
        CHECK(storage.calls == calls && !table.local_reserved(left).value());
        CHECK(table.release(reused.value(), 3) && table.status());
        CHECK(storage.live == charged - original_bytes);
    }
    CHECK(!storage.live);
}

Handle download(Table& table, u16 port, usize capacity, u32 uid = 7)
{
    auto opened = table.connect({left.address, port}, right, iss, table.now(), uid);
    CHECK(opened && transmit(table).fields.flags == tcp_syn);
    constexpr std::array scale{std::byte{3}, std::byte{3}, std::byte{4}};
    const auto block = pattern(1024);
    u32 seq = irs;
    const auto push = [&](u8 flags, Bytes options, Bytes data)
    {
        Packet p;
        p.length = build_tcp(
                       p.bytes,
                       right.address.ipv4(),
                       left.address.ipv4(),
                       1,
                       64,
                       {right.port, port, seq, iss + 1, flags, 60000},
                       options,
                       data
        )
                       .value();
        CHECK(!deliver(table, p).dropped);
        seq += data.size() + ((flags & tcp_syn) != 0);
    };
    push(tcp_syn | tcp_ack, scale, {});
    transmit(table);
    std::array<std::byte, 1024> bytes{};
    for (usize i = Table::receive_bytes; i < capacity; i += block.size())
    {
        push(tcp_ack, {}, block);
        CHECK(table.read(opened.value(), bytes).value() == block.size());
    }
    if (capacity > Table::receive_bytes)
    {
        CHECK(transmit(table).fields.window == std::min<usize>(capacity >> 4, 65535));
    }
    CHECK(table.state(opened.value()).value().transport.receive_capacity == capacity);
    return opened.value();
}

void idle_buffers()
{
    CountedStorage storage;
    Table table{{96}};
    CHECK(table.attach_storage(storage));
    const auto h = download(table, left.port, 32768);
    const auto state = [&] { return table.state(h).value().transport; };
    const u32 seq = state().receive_next;
    const auto data = pattern(32768);
    CHECK(table.write(h, data).value() == Table::send_bytes);
    while (state().send_buffered)
    {
        const auto packet = transmit(table);
        CHECK(!packet.payload.empty());
        CHECK(!deliver(
                   table,
                   peer({0, 0, seq, packet.fields.sequence + static_cast<u32>(packet.payload.size()), tcp_ack, 60000})
        )
                   .dropped);
    }
    CHECK(state().send_capacity > Table::send_bytes);
    table.take_changed([](Handle) {});
    CHECK(table.next_deadline() == Table::buffer_idle_ms);
    CHECK(table.tick(Table::buffer_idle_ms - 1) && state().receive_capacity == 32768);
    CHECK(table.tick(Table::buffer_idle_ms));
    CHECK(state().receive_capacity == Table::receive_bytes && state().send_capacity == Table::send_bytes);
    CHECK(storage.live == core_bytes + Table::receive_bytes + Table::send_bytes);
    CHECK(!table.set_buffer(h, false, Table::receive_bytes));
    const u32 acked = state().send_next;
    CHECK(deliver(table, peer({0, 0, seq - 1, acked, tcp_ack, 60000})).dropped);
    CHECK(transmit(table).fields.window == 2048);
    // The far edge survives both page return and a failed attempt to restore it.
    const auto last = peer({0, 0, seq + 32767, acked, tcp_ack, 60000}, Bytes{data}.last(1));
    storage.fail = storage.calls + 1;
    CHECK(deliver(table, last).dropped && !state().out_of_order && state().receive_next == seq);
    CHECK(!deliver(table, last).dropped && state().out_of_order == 1);
    CHECK(table.tick(2 * Table::buffer_idle_ms) && state().receive_capacity == 32768);
    for (u32 offset = 0; offset < 32767; offset += 1024)
    {
        CHECK(!deliver(
                   table,
                   peer(
                       {0, 0, seq + offset, acked, tcp_ack, 60000},
                       Bytes{data}.subspan(offset, std::min(1024u, 32767 - offset))
                   )
        )
                   .dropped);
    }
    std::array<std::byte, 32768> output{};
    CHECK(table.read(h, output).value() == data.size() && std::equal(data.begin(), data.end(), output.begin()));
    CHECK(table.release(h, table.now()));
    CHECK(storage.live == core_bytes + Table::receive_bytes + Table::send_bytes);
    CHECK(transmit(table).fields.flags & tcp_fin);
    const auto fin = peer({0, 0, seq + 32768, acked + 1, tcp_ack | tcp_fin, 60000});
    CHECK(!deliver(table, fin).dropped && storage.live == core_bytes);
    CHECK(transmit(table).fields.acknowledgment == seq + 32769);
    CHECK(!deliver(table, fin).dropped && transmit(table).fields.acknowledgment == seq + 32769);
    CHECK(table.local_reserved(left).value());
    CHECK(table.tick(table.now() + Table::retirement_ms) && !storage.live);
}

void restore_buffers()
{
    CountedStorage storage;
    Table table{{101}};
    CHECK(table.attach_storage(storage));
    const auto h = download(table, left.port, buffer_limit);
    const auto state = [&] { return table.state(h).value().transport; };
    const u32 seq = state().receive_next;
    CHECK(table.tick(Table::buffer_idle_ms));
    const auto calls = storage.calls;
    storage.largest = 0;
    const auto data = pattern(1);
    CHECK(!deliver(table, peer({0, 0, seq, iss + 1, tcp_ack, 60000}, data)).dropped);
    CHECK(transmit(table).fields.acknowledgment == seq + 1 && state().receive_buffered == 1);
    CHECK(!deliver(table, peer({0, 0, seq + 1, iss + 1, tcp_ack | tcp_fin, 60000})).dropped);
    CHECK(transmit(table).fields.acknowledgment == seq + 2 && state().state == State::close_wait);
    CHECK(storage.calls == calls);
}

void partial_restore()
{
    CountedStorage storage;
    Table table{{102}};
    CHECK(table.attach_storage(storage));
    const auto h = download(table, left.port, buffer_limit);
    const auto state = [&] { return table.state(h).value().transport; };
    const u32 seq = state().receive_next;
    CHECK(table.tick(Table::buffer_idle_ms));
    const auto data = pattern(65536);
    const auto push = [&](u32 at, usize count)
    { return deliver(table, peer({0, 0, seq + at, iss + 1, tcp_ack, 60000}, Bytes{data}.subspan(at, count))); };
    storage.largest = 15 * buffer_page;
    const auto calls = storage.calls;
    CHECK(!push(0, 1000).dropped && !push(32000, 1000).dropped);
    CHECK(storage.calls - calls <= 11);
    CHECK(state().receive_capacity == storage.largest && state().out_of_order == 1000);
    CHECK(push(65535, 1).dropped && state().out_of_order == 1000);
    const auto limited = transmit(table).fields;
    CHECK(limited.acknowledgment == seq + 1000 && limited.window == (storage.largest - 1000) / 16);
    std::vector<std::byte> output(data.size());
    for (usize offset : {0u, 64u})
    {
        CHECK(table.read(h, std::span{output}.subspan(offset, 64)).value() == 64);
        const auto update = transmit(table).fields;
        CHECK(update.acknowledgment == seq + 1000 && update.window == limited.window + (offset + 64) / 16);
    }
    // The smaller advertisement cannot disqualify data sent against the old window.
    storage.largest = buffer_limit;
    CHECK(!push(65535, 1).dropped);
    for (u32 at = 1000; at < 65535; at += 1000)
    {
        if (at != 32000)
        {
            CHECK(!push(at, std::min(1000u, 65535 - at)).dropped);
        }
    }
    CHECK(table.read(h, std::span{output}.subspan(128)).value() == data.size() - 128 && output == data);
}

// Unread data keeps this user's growth busy across a pressure sweep.
Handle active_download(Table& table, u16 port, u32 uid)
{
    const auto active = download(table, port, buffer_limit, uid);
    const auto seq = table.state(active).value().transport.receive_next;
    const auto data = pattern(1);
    Packet p;
    p.length = build_tcp(
                   p.bytes,
                   right.address.ipv4(),
                   left.address.ipv4(),
                   1,
                   64,
                   {right.port, port, seq, iss + 1, tcp_ack, 60000},
                   {},
                   data
    )
                   .value();
    CHECK(!deliver(table, p).dropped);
    CHECK(transmit(table).fields.acknowledgment == seq + 1);
    return active;
}

void growth_owners()
{
    CountedStorage storage;
    Table table{{103}};
    CHECK(table.attach_storage(storage));
    const auto first = download(table, left.port, buffer_limit);
    const auto second = download(table, left.port + 1, buffer_limit, 8);
    CHECK(table.tick(Table::buffer_idle_ms));
    CHECK(table.state(first).value().transport.receive_capacity == Table::receive_bytes);
    CHECK(table.state(second).value().transport.receive_capacity == Table::receive_bytes);
    const auto third = download(table, left.port + 2, buffer_limit, 9);
    const auto active = active_download(table, left.port + 3, 7);
    const auto state = [&] { return table.state(first).value().transport; };
    const auto data = pattern(1);
    const u32 seq = state().receive_next;
    // A busy receiver of the same UID leaves just 16 KiB of growth.
    const auto far = peer({0, 0, seq + 32768, iss + 1, tcp_ack, 60000}, data);
    CHECK(deliver(table, far).dropped && !state().out_of_order);
    CHECK(transmit(table).fields.acknowledgment == seq);
    CHECK(table.state(third).value().transport.receive_capacity == buffer_limit);
    net_cost::counts.scans = 0;
    CHECK(deliver(table, far).dropped && net_cost::counts.scans < Table::connection_slots);
    CHECK(transmit(table).fields.acknowledgment == seq);
    CHECK(!deliver(table, peer({0, 0, seq + 32767, iss + 1, tcp_ack, 60000}, data)).dropped);
    CHECK(state().out_of_order == 1 && state().receive_capacity == 32768);
    CHECK(!table.set_buffer(first, false, 32768));
    std::array<std::byte, 1> byte{};
    CHECK(table.read(active, byte).value() == 1);
    CHECK(!deliver(table, far).dropped && state().out_of_order == 2);
    CHECK(
        state().receive_capacity == buffer_limit
        && table.state(active).value().transport.receive_capacity == Table::receive_bytes
    );
}

void time_wait_reader()
{
    CountedStorage storage;
    Table table{{97}};
    CHECK(table.attach_storage(storage));
    auto h = download(table, left.port, Table::receive_bytes);
    CHECK(table.shutdown_write(h) && (transmit(table).fields.flags & tcp_fin));
    auto data = pattern(200);
    CHECK(!deliver(table, peer({0, 0, irs + 1, iss + 2, tcp_ack | tcp_fin, 60000}, data)).dropped);
    CHECK(table.state(h).value().transport.state == State::time_wait);
    CHECK(!table.state(h).value().transport.send_capacity);
    std::array<std::byte, 200> result{};
    CHECK(table.read(h, result).value() == data.size() && std::equal(data.begin(), data.end(), result.begin()));
    CHECK(storage.live == core_bytes && !table.state(h).value().transport.receive_capacity);
    CHECK(table.read(h, result).value() == 0 && transmit(table).fields.acknowledgment == irs + 202);
}

void growth_reserve()
{
    CountedStorage storage;
    Table table{{98}};
    CHECK(table.attach_storage(storage));
    const auto first = download(table, left.port, buffer_limit);
    const auto second = download(table, left.port + 1, buffer_limit, 8);
    for (usize i = 2; i < Table::connection_slots; ++i)
    {
        const Endpoint local{left.address, static_cast<u16>(left.port + i)};
        const auto uid = i <= Table::user_connections ? 7 : 8;
        CHECK(table.connect(local, right, iss, 0, uid));
    }
    CHECK(table.pools().connections == Table::connection_slots);
    CHECK(table.state(first).value().transport.receive_capacity == buffer_limit);
    CHECK(table.state(second).value().transport.receive_capacity == buffer_limit);
}

void memory_reclaim()
{
    CountedStorage storage;
    Table table{{99}};
    CHECK(table.attach_storage(storage));
    for (u16 i = 0; i < 2; ++i)
    {
        auto h = download(table, left.port + i, Table::receive_bytes);
        CHECK(table.release(h, table.now()) && (transmit(table).fields.flags & tcp_fin));
        Packet p;
        p.length = build_tcp(
                       p.bytes,
                       right.address.ipv4(),
                       left.address.ipv4(),
                       1,
                       64,
                       {right.port, static_cast<u16>(left.port + i), irs + 1, iss + 2, tcp_ack, 60000},
                       {},
                       {}
        )
                       .value();
        CHECK(!deliver(table, p).dropped);
        CHECK(table.tick(table.now() + 1));
    }
    const auto idle = download(table, left.port + 2, 32768);
    storage.fail = storage.calls + 1;
    CHECK(table.connect({left.address, 33000}, right, iss, 2, 7));
    CHECK(table.pools().retiring == 2 && table.state(idle).value().transport.receive_capacity == Table::receive_bytes);
    // Exhaust just the UID account with free slots remaining.
    CHECK(table.connect({left.address, 33001}, right, iss, 2, 7, {buffer_limit, buffer_limit}));
    CHECK(table.connect({left.address, 33002}, right, iss, 2, 7, {buffer_limit, buffer_limit - 4 * 32768}));
    CHECK(table.connect({left.address, 33003}, right, iss, 2, 7));
    CHECK(table.pools().retiring == 1 && !table.local_reserved(left).value());
    CHECK(table.local_reserved({left.address, static_cast<u16>(left.port + 1)}).value());
}

// Only the part of the old window still backed can take the direct path.
void local_restore(std::optional<u64> pause = {})
{
    CountedStorage storage;
    Table table{{99}};
    CHECK(table.attach_storage(storage));
    constexpr IpAddress address{127, 0, 0, 1};
    auto source = [](Endpoint, Endpoint) -> Result<u32> { return iss; };
    u64 now = 1;
    const auto pump = [&] { CHECK(table.loopback(now, source)); };
    const auto listener = table.listen({address, 8000}, 1, 42);
    const auto sender = table.connect({address, 8001}, {address, 8000}, irs, now, 42);
    CHECK(listener && sender);
    pump();
    const auto accepted = table.accept(listener.value());
    CHECK(accepted);
    const auto receiver = accepted.value();
    const auto state = [&] { return table.state(receiver).value().transport; };
    const auto data = pattern(Table::send_bytes);
    std::array<std::byte, 2 * Table::send_bytes> output{};
    const auto exchange = [&]
    {
        CHECK(table.write(sender.value(), data).value() == data.size());
        // Slow start may need several rounds.
        for (usize got = 0, round = 0; got < data.size(); ++round)
        {
            CHECK(round < 8);
            pump();
            const auto part = table.read(receiver, std::span{output}.subspan(got));
            got += part ? part.value() : 0;
        }
        CHECK(std::equal(data.begin(), data.end(), output.begin()));
        pump();
    };
    for (usize i = 0; i < 64 && state().receive_capacity < 131072; ++i)
    {
        ++now;
        exchange();
    }
    const auto grown = state().receive_capacity;
    CHECK(grown >= 131072);
    // Use restarts the idle period of both ends.
    for (usize i = 0; i < 3; ++i)
    {
        now += Table::buffer_idle_ms / 2;
        exchange();
        CHECK(state().receive_capacity >= grown);
    }
    table.take_changed([](Handle) {});
    CHECK(table.next_deadline() == now + Table::buffer_idle_ms);
    now += Table::buffer_idle_ms;
    CHECK(table.tick(now));
    CHECK(state().receive_capacity == Table::receive_bytes);
    if (pause)
    {
        active_download(table, left.port, 42);
        const auto response = pattern(200000);
        const auto resume = now + *pause;
        usize sent{}, got{};
        while (got < response.size())
        {
            CHECK(now < resume + 100 && table.tick(now));
            if (sent < response.size())
            {
                auto n = table.write(sender.value(), Bytes{response}.subspan(sent));
                sent += n ? n.value() : 0;
            }
            pump();
            CHECK(table.state(sender.value()).value().transport.state == State::established);
            if (*pause && now == resume)
            {
                CHECK(!state().receive_window && !table.state(sender.value()).value().transport.peer_window);
            }
            if (now >= resume)
            {
                while (state().receive_buffered)
                {
                    const auto n = table.read(receiver, std::span{output}.first(4096));
                    CHECK(n && n.value() && got + n.value() <= response.size());
                    CHECK(std::equal(output.begin(), output.begin() + n.value(), response.begin() + got));
                    got += n.value();
                }
            }
            pump();
            now += now < resume ? std::min<u64>(resume - now, 100) : 1;
        }
        return;
    }
    const auto small = Bytes{data}.first(100);
    net_cost::counts.pairs = 0;
    CHECK(table.write(sender.value(), small).value() == small.size());
    pump();
    CHECK(net_cost::counts.pairs == 1 && table.read(receiver, output).value() == small.size());
    pump();
    // Two sends exceed the small ring, but not the credit offered before.
    const auto offered = [&] { return table.state(sender.value()).value().transport.congestion_window; };
    const auto window = offered();
    for (usize i = 0; i < 2; ++i)
    {
        CHECK(table.write(sender.value(), data).value() == data.size());
        pump();
    }
    CHECK(state().receive_buffered == 2 * data.size() && state().receive_capacity >= 2 * data.size());
    CHECK(offered() >= window); // Restoring the ring lost nothing.
    CHECK(table.read(receiver, output).value() == output.size());
    CHECK(std::equal(data.begin(), data.end(), output.begin()));
    CHECK(std::equal(data.begin(), data.end(), output.begin() + data.size()));
}

void wrapped_copy()
{
    Connection<600, 600, 536> c;
    establish(c);
    const auto data = pattern(500);
    CHECK(c.write(data).value() == 500);
    take(c, 101);
    input(c, peer({0, 0, irs + 1, iss + 501, tcp_ack, 60000}, data), 102);
    std::array<std::byte, 500> output{};
    CHECK(c.read(output).value() == 500);
    const auto part = Bytes{data}.first(200);
    input(c, peer({0, 0, irs + 501, iss + 501, tcp_ack, 60000}, part), 103);
    CHECK(!c.transfer<false>(
        200,
        0,
        false,
        [](Bytes first, Bytes tail)
        {
            CHECK(first.size() == 100 && tail.size() == 100);
            return Status::fault();
        }
    ));
    CHECK(c.snapshot().receive_buffered == 200);
    CHECK(c.read(output).value() == 200 && std::equal(part.begin(), part.end(), output.begin()));
    auto fill = [&](std::span<std::byte> first, std::span<std::byte> tail)
    {
        CHECK(first.size() == 100 && tail.size() == 100);
        std::copy_n(part.begin(), 100, first.begin());
        std::copy_n(part.begin() + 100, 100, tail.begin());
        return Status{};
    };
    CHECK(c.transfer<true>(200, 0, false, fill).value() == 200);
    Packet blocked;
    auto offer = c.prepare(blocked.bytes, 104);
    CHECK(offer && offer.value());
    CHECK(c.complete_transmit(offer.value()->token, false, 104));
    auto retry = seen(take(c, 105));
    CHECK(
        retry.fields.sequence == iss + 501
        && std::equal(part.begin(), part.end(), retry.payload.begin(), retry.payload.end())
    );
    auto retransmit = seen(take(c, 2105));
    CHECK(
        retransmit.fields.sequence == iss + 501
        && std::equal(part.begin(), part.end(), retransmit.payload.begin(), retransmit.payload.end())
    );
}

void acknowledgments()
{
    Connection<16384, 16384, 1460> c;
    establish(c);
    const auto data = pattern(45 * 1460);
    std::array<std::byte, 1460> output{};
    u64 now = 100;
    usize replies = 0, frames = 0;
    for (usize offset = 0; offset < data.size();)
    {
        const auto n = std::min(output.size(), data.size() - offset);
        input(
            c,
            peer({0, 0, irs + 1 + static_cast<u32>(offset), iss + 1, tcp_ack, 60000}, Bytes{data}.subspan(offset, n)),
            ++now
        );
        auto sent = next(c, now);
        CHECK(bool(sent) == (++frames % 2 == 0));
        offset += n;
        if (sent)
        {
            CHECK(sent->parsed().fields.acknowledgment == irs + 1 + offset);
            ++replies;
        }
        CHECK(c.read(output).value() == n);
        CHECK(!next(c, now));
    }
    CHECK(frames == 45 && replies == 22 && !next(c, now + 39));
    CHECK(c.next_deadline() == now + 40);
    Packet blocked;
    now += 40;
    auto offer = c.prepare(blocked.bytes, now);
    CHECK(offer && offer.value() && c.complete_transmit(offer.value()->token, false, now));
    CHECK(!c.next_deadline() && c.next_deadline(~u64{0}) == ~u64{0});
    CHECK(seen(take(c, now)).fields.acknowledgment == irs + 1 + data.size());
    CHECK(!next(c, now));
    CHECK(c.next_deadline() == ~u64{0});
    const auto one = Bytes{data}.first(1);
    const auto seq = irs + 1 + static_cast<u32>(data.size());
    input(c, peer({0, 0, seq, iss + 1, tcp_ack, 60000}, Bytes{data}.first(1460)), now);
    CHECK(!next(c, now));
    CHECK(c.write(one));
    CHECK(!c.next_deadline());
    auto piggyback = seen(take(c, now));
    CHECK(piggyback.payload.size() == 1 && piggyback.fields.acknowledgment == seq + 1460);
    CHECK(c.next_deadline() == c.snapshot().retransmit_deadline);
    CHECK(!next(c, now + 40));

    // FIN consumes space too, even when attached to the last byte.
    Connection<32, 8, 8> filled;
    establish(filled);
    input(filled, peer({0, 0, irs + 1, iss + 1, tcp_ack | tcp_fin, 60000}, Bytes{data}.first(8)), 101);
    CHECK(!filled.snapshot().eof && seen(take(filled, 101)).fields.acknowledgment == irs + 9);

    Connection<32, 8, 8> small;
    establish(small);
    input(small, peer({0, 0, irs + 1, iss + 1, tcp_ack, 60000}, Bytes{data}.first(8)), 101);
    CHECK(seen(take(small, 101)).fields.window == 0);
    CHECK(small.read(std::span{output}.first(1)).value() == 1);
    CHECK(!next(small, 102));
    input(small, peer({0, 0, irs + 9, iss + 1, tcp_ack, 60000}, one), 103);
    auto withheld = seen(take(small, 103));
    CHECK(!withheld.fields.window && withheld.fields.acknowledgment == irs + 9);
    CHECK(small.write(one) && !seen(take(small, 103)).fields.window);
    CHECK(small.read(std::span{output}.first(3)).value() == 3);
    CHECK(seen(take(small, 103)).fields.window == 4);

    // A read after an ACK has not yet extended the edge the sender sees.
    Connection<32, 28, 8> edge;
    establish(edge);
    auto part = Bytes{data}.first(8);
    input(edge, peer({0, 0, irs + 1, iss + 1, tcp_ack, 60000}, part), 101);
    CHECK(!next(edge, 101));
    input(edge, peer({0, 0, irs + 9, iss + 1, tcp_ack, 60000}, part), 102);
    CHECK(seen(take(edge, 102)).fields.window == 12);
    CHECK(edge.read(std::span{output}.first(8)).value() == 8 && !next(edge, 103));
    input(edge, peer({0, 0, irs + 17, iss + 1, tcp_ack, 60000}, part), 104);
    CHECK(seen(take(edge, 104)).fields.window == 12);
    input(edge, peer({0, 0, irs + 25, iss + 1, tcp_ack, 60000}, one), 105);
    CHECK(seen(take(edge, 105)).fields.acknowledgment == irs + 26);
}

void slow_start_and_peer_window()
{
    Big c;
    establish(c);
    const auto data = pattern(16000);
    CHECK(c.write(data).value() == 16000);
    std::deque<Packet> store;
    auto first = burst(c, 101, store);
    // RFC 5681 initial window: min(4 * 536, max(2 * 536, 4380)) = 2144 bytes.
    CHECK(first.size() == 4 && c.snapshot().in_flight == 2144 && c.snapshot().congestion_window == 2144);
    for (usize i = 0; i < first.size(); ++i)
    {
        CHECK(first[i].fields.sequence == iss + 1 + 536 * i && first[i].payload.size() == 536);
        CHECK(first[i].payload[0] == data[536 * i]);
    }
    // Slow start grows by at most one segment per ACK (RFC 5681 section 3.1).
    input(c, ack(iss + 1 + 536), 200);
    CHECK(c.snapshot().congestion_window == 2680 && c.snapshot().in_flight == 1608);
    for (u32 i = 2; i <= 4; ++i)
    {
        input(c, ack(iss + 1 + 536 * i), 200);
    }
    CHECK(c.snapshot().congestion_window == 4288 && c.snapshot().in_flight == 0 && !c.snapshot().flight);
    auto second = burst(c, 200, store);
    CHECK(second.size() == 8 && c.snapshot().in_flight == 4288);
    // A small peer window bounds the flight below the congestion window.
    Big narrow;
    establish(narrow, 1000);
    CHECK(narrow.write(data));
    store.clear();
    auto limited = burst(narrow, 101, store);
    CHECK(limited.size() == 2 && limited[0].payload.size() == 536 && limited[1].payload.size() == 464);
    CHECK(narrow.snapshot().in_flight == 1000);
    input(narrow, ack(iss + 1 + 536, 1000), 150);
    limited = burst(narrow, 150, store);
    CHECK(limited.size() == 1 && limited[0].payload.size() == 536 && narrow.snapshot().in_flight == 1000);
}

void fast_retransmit_and_recovery()
{
    Big c;
    establish(c);
    const auto data = pattern(16000, 7);
    CHECK(c.write(data));
    std::deque<Packet> store;
    auto flight = burst(c, 101, store);
    for (u32 i = 1; i <= 4; ++i)
    {
        input(c, ack(iss + 1 + 536 * i), 150);
    }
    flight = burst(c, 150, store);
    CHECK(flight.size() == 8);
    const u32 base = iss + 1 + 2144;
    // Segment base is lost; the peer acknowledges up to it once, then three duplicates.
    for (int i = 0; i < 2; ++i)
    {
        input(c, ack(base), 200 + i);
    }
    CHECK(c.snapshot().duplicate_acks == 2 && !c.snapshot().recovering && !next(c, 202));
    input(c, ack(base), 203);
    CHECK(c.snapshot().recovering && c.snapshot().duplicate_acks == 3);
    const u32 flight_bytes = 8 * 536;
    CHECK(
        c.snapshot().slow_start_threshold == flight_bytes / 2
        && c.snapshot().congestion_window == flight_bytes / 2 + 3 * 536
    );
    auto retransmitted = seen(take(c, 203));
    CHECK(
        retransmitted.fields.sequence == base && retransmitted.payload.size() == 536
        && retransmitted.payload[0] == data[2144]
    );
    CHECK(c.snapshot().retransmissions == 0);
    // Further duplicates inflate the window by one segment each and release new data.
    u32 window = c.snapshot().congestion_window;
    for (int i = 0; i < 4; ++i)
    {
        input(c, ack(base), 210 + i);
        CHECK(c.snapshot().congestion_window == window + 536 * (i + 1));
    }
    auto released = burst(c, 214, store);
    CHECK(!released.empty() && released[0].fields.sequence == iss + 1 + 2144 + 8 * 536);
    // A partial ACK (a second hole) retransmits the next missing segment at once.
    input(c, ack(base + 3 * 536), 220);
    CHECK(c.snapshot().recovering);
    auto hole = seen(take(c, 220));
    CHECK(hole.fields.sequence == base + 3 * 536 && hole.payload[0] == data[2144 + 3 * 536]);
    // The full ACK ends recovery with the window at the threshold.
    const u32 high = c.snapshot().send_next;
    // Another partial ACK and the full ACK arrive before output.
    input(c, ack(base + 4 * 536), 229);
    input(c, ack(high), 230);
    CHECK(!c.snapshot().recovering && c.snapshot().congestion_window <= flight_bytes / 2 + 536);
    CHECK(c.snapshot().congestion_window >= 536);
    CHECK(seen(take(c, 230)).fields.sequence == high);
}

void timeout_goes_back()
{
    Big c;
    establish(c);
    const auto data = pattern(8000, 3);
    CHECK(c.write(data));
    std::deque<Packet> store;
    auto flight = burst(c, 101, store);
    CHECK(flight.size() == 4);
    const u64 deadline = c.snapshot().retransmit_deadline;
    CHECK(deadline == 101 + 1000 && !next(c, deadline - 1));
    auto retry = seen(take(c, deadline));
    CHECK(retry.fields.sequence == iss + 1 && retry.payload.size() == 536);
    CHECK(c.snapshot().retransmissions == 1 && c.snapshot().rto_ms == 2000);
    CHECK(c.snapshot().congestion_window == 536 && c.snapshot().slow_start_threshold == 1072);
    CHECK(c.snapshot().send_next == iss + 1 + 536 && !next(c, deadline));
    // The ACK of the head restarts the timer, grows the window, and the rest is resent in order.
    input(c, ack(iss + 1 + 536), deadline + 10);
    CHECK(c.snapshot().retransmissions == 0 && c.snapshot().congestion_window == 1072);
    auto resent = burst(c, deadline + 10, store);
    CHECK(
        resent.size() == 2 && resent[0].fields.sequence == iss + 1 + 536 && resent[1].fields.sequence == iss + 1 + 1072
    );
    // Karn: retransmitted data gives no RTT sample.
    input(c, ack(iss + 1 + 1608), deadline + 500);
    CHECK(c.snapshot().rto_ms == 2000);
}

void reassembly()
{
    Connection<1024, 2048, 536> c;
    establish(c);
    const auto data = pattern(1500, 9);
    const auto segment = [&](usize at, usize size, u8 flags = tcp_ack)
    { return peer({0, 0, irs + 1 + static_cast<u32>(at), iss + 1, flags, 60000}, Bytes{data.data() + at, size}); };
    // Third, then second segment arrive first; each elicits an immediate duplicate ACK.
    input(c, segment(1000, 500, tcp_ack | tcp_fin), 200);
    auto dup = seen(take(c, 200));
    CHECK(
        dup.fields.acknowledgment == irs + 1 && c.snapshot().out_of_order == 500 && c.snapshot().receive_buffered == 0
    );
    input(c, segment(500, 500), 201);
    take(c, 201);
    CHECK(c.snapshot().out_of_order == 1000 && c.snapshot().state == State::established);
    // A retransmitted overlap inside a kept range changes nothing.
    input(c, segment(600, 100), 202);
    take(c, 202);
    CHECK(c.snapshot().out_of_order == 1000);
    // The first segment fills the gap: all bytes and the kept FIN take effect.
    input(c, segment(0, 500), 203);
    auto all = seen(take(c, 203));
    CHECK(all.fields.acknowledgment == irs + 1 + 1500 + 1 && c.snapshot().receive_buffered == 1500);
    CHECK(c.snapshot().out_of_order == 0 && c.snapshot().eof && c.snapshot().state == State::close_wait);
    std::vector<std::byte> read(1500);
    CHECK(c.read(read).value() == 1500 && read == data);

    // More disjoint ranges than records: the excess is dropped, not corrupted.
    Connection<1024, 4096, 536> d;
    establish(d);
    const auto many = pattern(4000, 11);
    const auto piece = [&](usize at)
    { return peer({0, 0, irs + 1 + static_cast<u32>(at), iss + 1, tcp_ack, 60000}, Bytes{many.data() + at, 100}); };
    for (usize i = 1; i <= d.max_out_of_order + 2; ++i)
    {
        input(d, piece(i * 200), 300);
        take(d, 300);
    }
    CHECK(d.snapshot().out_of_order == d.max_out_of_order * 100 && d.snapshot().receive_buffered == 0);
    for (usize at = 0; at < many.size(); at += 100)
    {
        input(d, piece(at), 301);
        take(d, 301);
    }
    CHECK(d.snapshot().receive_next == irs + 1 + many.size() && d.snapshot().out_of_order == 0);
    std::vector<std::byte> got(many.size());
    CHECK(d.read(got).value() == many.size() && got == many);
}

void simultaneous_probes()
{
    Connection<32, 8, 8> a, b;
    CHECK(b.passive_open(right, irs, 0) && a.active_open(left, right, iss, 0));
    input(b, take(a, 0), 1);
    input(a, take(b, 1), 2);
    input(b, take(a, 2), 3);
    CHECK(a.write(pattern(9)) && b.write(pattern(9)));
    auto exchange = [&](u64 now)
    {
        auto pa = take(a, now), pb = take(b, now);
        input(a, pb, now);
        input(b, pa, now);
    };
    exchange(4);
    exchange(5);
    CHECK(!next(a, 6) && !next(b, 6));
    u64 now = 1006;
    for (usize i = 0; i < 12; ++i)
    {
        exchange(now);
        exchange(now);
        CHECK(!next(a, now) && !next(b, now));
        CHECK(!a.snapshot().retransmissions && !b.snapshot().retransmissions);
        now = a.snapshot().retransmit_deadline;
    }
    auto pa = take(a, now), pb = take(b, now);
    std::array<std::byte, 8> read{};
    CHECK(a.read(read).value() == 8 && b.read(read).value() == 8);
    input(a, pb, now);
    input(b, pa, now);
    exchange(now);
    // The first ACKs crossed one byte behind the new receive heads.
    CHECK(a.snapshot().send_buffered == 1 && b.snapshot().send_buffered == 1);
    exchange(now);
    CHECK(!a.snapshot().send_buffered && !b.snapshot().send_buffered);
    CHECK(!next(a, now) && !next(b, now));
    CHECK(a.read(read).value() == 1 && b.read(read).value() == 1);
}

void persist_shrink()
{
    Big c;
    establish(c);
    CHECK(c.write(pattern(64)));
    CHECK(seen(take(c, 101)).payload.size() == 64);
    input(c, ack(iss + 1, 0), 102);
    auto probe = seen(take(c, 1102));
    CHECK(probe.payload.size() == 1 && probe.fields.sequence == iss + 1);
    // The whole earlier flight can still be acknowledged.
    input(c, ack(iss + 65, 0), 1103);
    CHECK(!c.snapshot().send_buffered && !c.snapshot().flight);
}

void persist_deadlines()
{
    Big c;
    establish(c, 0);
    CHECK(c.write(pattern(2)) && !next(c, 101));
    CHECK(c.next_deadline() == 1101);
    take(c, 1101);
    for (usize i = 0; i < Big::max_retransmissions; ++i)
    {
        take(c, c.snapshot().retransmit_deadline);
    }
    const u64 due = c.snapshot().retransmit_deadline;
    input(c, ack(iss + 1, 1), due - 1);
    Packet failed;
    auto plan = c.prepare(failed.bytes, due - 1);
    CHECK(plan && plan.value() && c.complete_transmit(plan.value()->token, false, due - 1));
    CHECK(!c.snapshot().retransmissions && c.tick(due));
    CHECK(seen(take(c, due + 1)).payload.size() == 1);
    CHECK(c.snapshot().retransmit_deadline == due + 1 + c.snapshot().rto_ms && !next(c, due + 2));

    Big f;
    establish(f, 0);
    CHECK(f.shutdown_write() && !next(f, 101));
    input(f, peer({0, 0, irs + 1, iss + 1, tcp_ack, 0}, pattern(1)), 1101);
    auto reply = seen(take(f, 1101));
    CHECK(reply.fields.sequence == iss + 1 && reply.fields.acknowledgment == irs + 2);
    u64 now = 1101;
    for (usize i = 0; i < 2 * Big::max_retransmissions; ++i)
    {
        auto probe = seen(take(f, now));
        CHECK(probe.fields.sequence == iss && probe.fields.acknowledgment == irs + 2);
        input(f, peer({0, 0, irs + 2, iss + 1, tcp_ack, 0}), now + 1);
        CHECK(!f.snapshot().retransmissions && f.snapshot().state == State::established);
        now = f.snapshot().retransmit_deadline;
    }
    for (usize i = 0; i <= Big::max_retransmissions; ++i)
    {
        auto probe = seen(take(f, now));
        CHECK(probe.fields.sequence == iss && probe.fields.acknowledgment == irs + 2);
        now = f.snapshot().retransmit_deadline;
    }
    CHECK(f.tick(now) && f.snapshot().failure == Failure::timed_out);
}

void stale_window()
{
    Big c;
    establish(c, 100);
    CHECK(c.write(pattern(200)));
    CHECK(seen(take(c, 101)).payload.size() == 100);
    input(c, peer({0, 0, irs + 2, iss + 1, tcp_ack, 100}, pattern(1)), 102);
    take(c, 102);
    input(c, peer({0, 0, irs + 1, iss + 101, tcp_ack, 0}, pattern(1)), 103);
    CHECK(c.snapshot().send_unacknowledged == iss + 101 && !c.snapshot().peer_window);
    CHECK(seen(take(c, 103)).payload.empty() && !next(c, 103));
}

void fin_window()
{
    Big c;
    establish(c, 1);
    CHECK(c.write(pattern(1)) && c.shutdown_write());
    CHECK(seen(take(c, 101)).payload.size() == 1);
    CHECK(!next(c, 102));
    input(c, ack(iss + 2, 0), 103);
    CHECK(!next(c, 103));
    CHECK(seen(take(c, 1103)).fields.flags == tcp_ack);
    input(c, ack(iss + 2, 1), 1104);
    CHECK(seen(take(c, 1104)).fields.flags == (tcp_fin | tcp_ack));
}

void fin_persist()
{
    Big c;
    establish(c, 0);
    CHECK(c.shutdown_write());
    CHECK(!next(c, 101) && !next(c, 1100));
    Packet pending;
    auto prepared = c.prepare(pending.bytes, 1101);
    CHECK(prepared && prepared.value());
    CHECK(c.complete_transmit(prepared.value()->token, false, 1101));
    auto probe = seen(take(c, 1101));
    CHECK(probe.fields.flags == tcp_ack && probe.payload.empty() && probe.fields.sequence == iss);
    CHECK(c.snapshot().send_next == iss + 1 && !c.snapshot().flight && !next(c, 1101));
    input(c, ack(iss + 1, 0), 1102);
    CHECK(!next(c, 3100));
    probe = seen(take(c, 3101));
    CHECK(probe.fields.sequence == iss && probe.fields.flags == tcp_ack && probe.payload.empty());
    input(c, ack(iss + 1, 1), 3102);
    auto fin = seen(take(c, 3102));
    CHECK(fin.fields.sequence == iss + 1 && fin.fields.flags == (tcp_ack | tcp_fin));
    input(c, ack(iss + 2), 3103);
    CHECK(c.snapshot().state == State::fin_wait_2 && !next(c, 10000));
}

void responsive_zero_window()
{
    Big c;
    establish(c, 0);
    const auto data = pattern(3);
    CHECK(c.write(data) && !next(c, 101));
    const auto cwnd = c.snapshot().congestion_window;
    u64 now = 1101;
    for (usize i = 0; i < 2 * Big::max_retransmissions; ++i)
    {
        auto probe = seen(take(c, now));
        CHECK(probe.payload.size() == 1 && probe.fields.sequence == iss + 1);
        input(c, ack(iss + 1, 0), now + 1);
        const auto state = c.snapshot();
        CHECK(state.state == State::established && state.send_buffered == data.size());
        CHECK(!state.duplicate_acks && !state.retransmissions && state.congestion_window == cwnd);
        CHECK(!next(c, now + 1));
        now = state.retransmit_deadline;
    }
    input(c, ack(iss + 1, 1), now - 1);
    auto retry = seen(take(c, now - 1));
    CHECK(retry.fields.sequence == iss + 1 && retry.payload.size() == 1 && retry.payload[0] == data[0]);
    CHECK(c.tick(now) && !next(c, now));
    input(c, ack(iss + 2), now + 1);
    CHECK(seen(take(c, now + 1)).payload.size() == 2);

    Big silent;
    establish(silent, 0);
    CHECK(silent.write(data) && !next(silent, 101));
    take(silent, 1101);
    for (usize i = 0; i < Big::max_retransmissions; ++i)
    {
        take(silent, silent.snapshot().retransmit_deadline);
    }
    CHECK(silent.tick(silent.snapshot().retransmit_deadline));
    CHECK(silent.snapshot().failure == Failure::timed_out);
}

void zero_window_probe()
{
    Big c;
    establish(c);
    const auto data = pattern(3000, 5);
    CHECK(c.write(data));
    std::deque<Packet> store;
    burst(c, 101, store);
    // The peer takes everything but closes its window.
    for (u32 i = 1; i <= 3; ++i)
    {
        input(c, ack(iss + 1 + 536 * i), 150);
    }
    input(c, ack(iss + 1 + 2144, 0), 150);
    CHECK(!c.snapshot().flight && !next(c, 150) && !next(c, 1149));
    auto probe = seen(take(c, 1150));
    CHECK(probe.payload.size() == 1 && probe.fields.sequence == iss + 1 + 2144 && probe.payload[0] == data[2144]);
    // An unanswered probe is retransmitted with backoff.
    auto again = seen(take(c, 3150));
    CHECK(again.fields.sequence == iss + 1 + 2144 && c.snapshot().retransmit_deadline == 7150);
    // The window reopens with the probe byte acknowledged.
    input(c, ack(iss + 1 + 2145, 4096), 3200);
    auto rest = burst(c, 3200, store);
    usize sent = 0;
    for (const auto& s : rest)
    {
        sent += s.payload.size();
    }
    CHECK(sent == 3000 - 2145 && rest[0].fields.sequence == iss + 1 + 2145);
}

// IPv6 segments carry the same state machine; the table demultiplexes both
// families and refuses mixed endpoints.
void ipv6_endpoints()
{
    Connection<4096, 4096, 1460> small;
    CHECK(small.active_open(left6, right6, 100, 0));
    Packet request;
    auto plan = small.prepare(request.bytes, 0, 1, 1280);
    CHECK(plan && plan.value());
    request.length = plan.value()->length;
    auto offer = tcp<Ipv6Family>(ipv6(request.view()).value());
    CHECK(offer && offer.value().options.size() == 12 && be16(offer.value().options, 2) == 1220);
    CHECK(small.complete_transmit(plan.value()->token, true, 0));

    Connection<> mixed;
    CHECK(!mixed.active_open(left6, right, 1, 0) && !mixed.active_open(left, right6, 1, 0));
    Connection<> client;
    CHECK(client.active_open(left6, right6, 100, 0));
    auto syn = take(client, 0);
    CHECK(ip_version(syn.view()) == 6);
    auto ip = ipv6(syn.view());
    CHECK(ip && ip.value().source == left6.address.ipv6() && ip.value().destination == right6.address.ipv6());
    auto segment = tcp<Ipv6Family>(ip.value());
    CHECK(segment && segment.value().fields.flags == tcp_syn);
    EndpointTable<> table{TableIdentity{77}};
    auto listener = table.listen(right6, 2);
    CHECK(listener);

    struct Iss
    {
        Result<u32> operator()(Endpoint, Endpoint)
        {
            return u32{9000};
        }
    } iss;

    auto corrupt = syn;
    corrupt.bytes[56] ^= std::byte{1};
    CHECK(!table.ingest(corrupt.view(), 1, iss));
    CHECK(!table.ingest(syn.view().first(syn.length - 1), 1, iss));
    CHECK(!table.pools().connections);
    auto ingested = table.ingest(syn.view(), 1, iss);
    CHECK(ingested && ingested.value().allocated && !ingested.value().dropped);
    // An IPv4 SYN for the same port does not reach the IPv6 listener.
    Connection<> v4;
    CHECK(v4.active_open(left, Endpoint{IpAddress{10, 0, 0, 3}, 8080}, 5, 0));
    auto syn4 = take(v4, 0);
    auto other = table.ingest(syn4.view(), 2, iss);
    CHECK(other && !other.value().matched && other.value().dropped);
    std::array<std::byte, EndpointTable<>::packet_capacity> out{};
    auto prepared = table.prepare(out, 3);
    CHECK(prepared && prepared.value());
    auto synack_ip = ipv6({out.data(), prepared.value()->length});
    CHECK(synack_ip);
    auto synack = tcp<Ipv6Family>(synack_ip.value());
    CHECK(synack && synack.value().fields.flags == (tcp_syn | tcp_ack) && synack.value().fields.acknowledgment == 101);
    CHECK(table.complete(prepared.value()->ticket, true, 3));
    Packet reply;
    reply.length = prepared.value()->length;
    for (usize i = 0; i < reply.length; ++i)
    {
        reply.bytes[i] = out[i];
    }
    input(client, reply, 4);
    CHECK(client.snapshot().state == State::established);
    auto final = take(client, 4);
    corrupt = final;
    corrupt.bytes[56] ^= std::byte{1};
    CHECK(!table.ingest(corrupt.view(), 5, iss));
    CHECK(!table.accept(listener.value()));
    CHECK(table.ingest(final.view(), 5, iss));
    auto child = table.accept(listener.value());
    CHECK(child);
    auto state = table.state(child.value());
    CHECK(state && state.value().peer == left6 && state.value().local == right6);
    CHECK(state.value().transport.state == State::established);
}

// Two endpoints over a channel that drops and reorders: the whole stream and
// both FINs arrive intact.
void lossy_transfer(u32 seed, u32 drop_percent, Endpoint left, Endpoint right)
{
    Connection<8192, 4096, 536> a, b;
    CHECK(b.passive_open(right, 7000, 0) && a.active_open(left, right, 100, 0));

    struct Flight
    {
        u64 at;
        bool to_b;
        Packet packet;
    };

    std::deque<Flight> wire;
    u32 random = seed;
    const auto chance = [&](u32 percent)
    {
        random = random * 1664525u + 1013904223u;
        return (random >> 8) % 100 < percent;
    };
    const auto stream = pattern(30000, seed);
    usize written = 0;
    std::vector<std::byte> received;
    bool closed = false;
    u64 now = 0;
    for (u32 round = 0; round < 200000
                        && !(
                            b.snapshot().state == State::close_wait && received.size() == stream.size()
                            && a.snapshot().state == State::fin_wait_2
                        );
         ++round)
    {
        if (a.snapshot().state == State::established && written < stream.size())
        {
            auto w = a.write(Bytes{stream.data() + written, stream.size() - written});
            if (w)
            {
                written += w.value();
            }
        }
        if (written == stream.size() && !closed && a.snapshot().state == State::established)
        {
            CHECK(a.shutdown_write());
            closed = true;
        }
        for (auto* side : {&a, &b})
        {
            while (auto p = next(*side, now))
            {
                if (chance(drop_percent))
                {
                    continue;
                }
                // Reordering: some packets take 5 ms longer.
                wire.push_back({now + (chance(20) ? 5u : 1u), side == &a, *p});
            }
        }
        bool moved = false;
        for (usize i = 0; i < wire.size();)
        {
            if (wire[i].at > now)
            {
                ++i;
                continue;
            }
            auto f = wire[i];
            wire.erase(wire.begin() + static_cast<long>(i));
            auto& target = f.to_b ? b : a;
            static_cast<void>(target.receive(f.packet.view(), now));
            moved = true;
        }
        std::array<std::byte, 700> buffer{};
        for (;;)
        {
            auto r = b.read(buffer);
            if (!r || !r.value())
            {
                break;
            }
            received.insert(received.end(), buffer.begin(), buffer.begin() + static_cast<long>(r.value()));
        }
        if (!moved && wire.empty())
        {
            // Idle: jump to the next timer.
            u64 wake = now + 50;
            for (auto* side : {&a, &b})
            {
                if (side->snapshot().flight)
                {
                    wake = std::min(wake, side->snapshot().retransmit_deadline);
                }
            }
            now = wake > now ? wake : now + 1;
        }
        else
        {
            ++now;
        }
        CHECK(a.snapshot().failure == Failure::none && b.snapshot().failure == Failure::none);
    }
    CHECK(received == stream);
    CHECK(b.snapshot().eof && b.snapshot().state == State::close_wait && a.snapshot().state == State::fin_wait_2);
}
} // namespace

// ICMP errors about the connection's own segments, built as a router would
// send them and parsed back through the classifier and the quote parser.
template <class Family>
struct IcmpReport
{
    Packet packet;
    IcmpErrorClass error;
    IcmpQuote<Family> quote;
};

template <class Family = Ipv4Family>
IcmpReport<Family> icmp_about(const Packet& offending, u8 type, u8 code, u32 rest = 0)
{
    IcmpReport<Family> r;
    typename Family::Address router{}, local{};
    if constexpr (Family::version == 4)
    {
        router = Ipv4{10, 0, 0, 1};
        local = left.address.ipv4();
    }
    else
    {
        router = right6.address.ipv6();
        router[15] = 1;
        local = left6.address.ipv6();
    }
    auto n = build_icmp_error<Family>(r.packet.bytes, router, local, 7, type, code, rest, offending.view());
    CHECK(n);
    r.packet.length = n.value();
    Result<Icmp> message = Status::invalid_argument("unparsed");
    if constexpr (Family::version == 4)
    {
        auto ip = ipv4(r.packet.view());
        CHECK(ip);
        message = icmp<Family>(ip.value());
    }
    else
    {
        auto ip = ipv6(r.packet.view());
        CHECK(ip);
        message = icmp<Family>(ip.value());
    }
    CHECK(message);
    r.error = classify_icmp_error<Family>(message.value());
    auto quote = icmp_quote<Family>(message.value());
    CHECK(quote);
    r.quote = quote.value();
    return r;
}

// Every retransmission until the connection gives up.
template <class C>
void exhaust(C& c)
{
    for (usize i = 0; i < 64 && c.snapshot().state != State::closed; ++i)
    {
        const u64 now = c.snapshot().retransmit_deadline;
        CHECK(c.tick(now));
        while (next(c, now))
        {
        }
    }
    CHECK(c.snapshot().state == State::closed);
}

void icmp_errors()
{
    using K = IcmpErrorKind;
    // A hard error during the handshake ends it with that failure.
    {
        Big c;
        CHECK(c.active_open(left, right, iss, 0));
        const auto syn = take(c, 0);
        const auto r = icmp_about(syn, icmpv4::unreachable, icmpv4::port_unreachable);
        CHECK(r.error.kind == K::refused && r.error.hard && r.quote.protocol == 6 && r.quote.sequence == iss);
        CHECK(r.quote.source == left.address.ipv4() && r.quote.destination == right.address.ipv4());
        CHECK(r.quote.source_port == left.port && r.quote.destination_port == right.port);
        // A quoted sequence outside [SND.UNA, SND.MAX) is not this connection's.
        auto stale = c.icmp_error(r.error, iss + 1, 5);
        CHECK(stale && !stale.value());
        CHECK(c.snapshot().state == State::syn_sent);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 5);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().state == State::closed && c.snapshot().failure == Failure::refused);
        auto closed = c.icmp_error(r.error, iss, 6);
        CHECK(closed && !closed.value());
        // Reported once (sock_error); the failure itself stays.
        CHECK(c.snapshot().error_pending && c.take_error() == Failure::refused);
        CHECK(
            !c.snapshot().error_pending && c.take_error(true) == Failure::none
            && c.snapshot().failure == Failure::refused
        );
    }
    // A soft error is remembered and named when the handshake times out.
    {
        Big c;
        CHECK(c.active_open(left, right, iss, 0));
        const auto syn = take(c, 0);
        const auto r = icmp_about(syn, icmpv4::unreachable, icmpv4::host_unreachable);
        CHECK(r.error.kind == K::host_unreachable && !r.error.hard);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 5);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().state == State::syn_sent);
        exhaust(c);
        CHECK(c.snapshot().failure == Failure::host_unreachable);
    }
    // Established, a hard error is only remembered and acknowledged progress forgets it.
    {
        Big c;
        establish(c);
        const auto data = pattern(1000, 5);
        CHECK(c.write(data));
        std::deque<Packet> store;
        CHECK(burst(c, 101, store).size() == 2);
        const auto r = icmp_about(store.front(), icmpv4::unreachable, icmpv4::port_unreachable);
        CHECK(r.quote.sequence == iss + 1);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 110);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().state == State::established && c.snapshot().failure == Failure::none);
        input(c, ack(iss + 1 + 536), 120);
        exhaust(c);
        CHECK(c.snapshot().failure == Failure::timed_out);
    }
    {
        Big c;
        establish(c);
        const auto data = pattern(1000, 5);
        CHECK(c.write(data));
        std::deque<Packet> store;
        CHECK(burst(c, 101, store).size() == 2);
        const auto r = icmp_about(store.back(), icmpv4::time_exceeded, 0);
        CHECK(r.error.kind == K::host_unreachable && !r.error.hard && r.quote.sequence == iss + 1 + 536);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 110);
        CHECK(taken && taken.value());
        // SO_ERROR takes a soft error (sk_err_soft); a read does not.
        CHECK(!c.snapshot().error_pending && c.take_error() == Failure::none);
        CHECK(c.take_error(true) == Failure::host_unreachable && c.take_error(true) == Failure::none);
        taken = c.icmp_error(r.error, r.quote.sequence, 111);
        CHECK(taken && taken.value());
        exhaust(c);
        CHECK(c.snapshot().failure == Failure::host_unreachable && c.snapshot().error_pending);
    }
    // Fragmentation needed lowers the segment size and resends the head at it.
    {
        Connection<16384, 4096, 1460> c;
        CHECK(c.active_open(left, right, iss, 0));
        take(c, 0);
        const std::array<std::byte, 4> mss{std::byte{2}, std::byte{4}, std::byte{0x05}, std::byte{0xb4}};
        Packet synack;
        TcpFields fields{0, 0, irs, iss + 1, tcp_syn | tcp_ack, 60000};
        fields.source_port = right.port;
        fields.destination_port = left.port;
        auto n = build_tcp(
            synack.bytes,
            right.address.ipv4(),
            left.address.ipv4(),
            10,
            64,
            fields,
            Bytes{mss.data(), mss.size()},
            {}
        );
        CHECK(n);
        synack.length = n.value();
        input(c, synack, 100);
        take(c, 100);
        CHECK(c.snapshot().state == State::established && c.snapshot().peer_mss == 1460);
        const auto data = pattern(3000, 6);
        CHECK(c.write(data));
        std::deque<Packet> store;
        auto flight = burst(c, 101, store);
        CHECK(flight.size() >= 2 && flight[0].payload.size() == 1460);
        const auto r = icmp_about(store.front(), icmpv4::unreachable, 4, 1000);
        CHECK(r.error.kind == K::mtu && r.error.mtu == 1000);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 110);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().peer_mss == 1460 && c.snapshot().state == State::established);
        const auto resent = seen(take(c, 111));
        CHECK(resent.fields.sequence == iss + 1 && resent.payload.size() == 960);
        // A report below the IPv4 minimum is clamped to 576.
        taken = c.icmp_error({K::mtu, false, 68}, iss + 1, 112);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().peer_mss == 1460);
        CHECK(seen(take(c, 113)).payload.size() == 536);
    }
    // A path MTU learned during the handshake survives the SYN-ACK's MSS option.
    {
        Connection<16384, 4096, 1460> c;
        CHECK(c.active_open(left, right, iss, 0));
        const auto syn = take(c, 0);
        const auto r = icmp_about(syn, icmpv4::unreachable, 4, 1000);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 5);
        CHECK(taken && taken.value());
        const std::array<std::byte, 4> mss{std::byte{2}, std::byte{4}, std::byte{0x05}, std::byte{0xb4}};
        Packet synack;
        TcpFields fields{0, 0, irs, iss + 1, tcp_syn | tcp_ack, 60000};
        fields.source_port = right.port;
        fields.destination_port = left.port;
        auto n = build_tcp(
            synack.bytes,
            right.address.ipv4(),
            left.address.ipv4(),
            10,
            64,
            fields,
            Bytes{mss.data(), mss.size()},
            {}
        );
        CHECK(n);
        synack.length = n.value();
        input(c, synack, 100);
        take(c, 100);
        CHECK(c.snapshot().state == State::established && c.snapshot().peer_mss == 1460);
        CHECK(c.snapshot().congestion_window == 3840);
        CHECK(c.write(pattern(1460)));
        CHECK(seen(take(c, 101)).payload.size() == 960);
    }
    // IPv6: port unreachable refuses the handshake; parameter problem is hard too.
    {
        Connection<> c;
        CHECK(c.active_open(left6, right6, iss, 0));
        const auto syn = take(c, 0);
        const auto r = icmp_about<Ipv6Family>(syn, icmpv6::unreachable, icmpv6::port_unreachable);
        CHECK(r.error.kind == K::refused && r.error.hard && r.quote.protocol == 6 && r.quote.sequence == iss);
        CHECK(r.quote.source == left6.address.ipv6() && r.quote.destination_port == right6.port);
        auto taken = c.icmp_error(r.error, r.quote.sequence, 5);
        CHECK(taken && taken.value());
        CHECK(c.snapshot().state == State::closed && c.snapshot().failure == Failure::refused);
        const auto p = icmp_about<Ipv6Family>(syn, icmpv6::parameter_problem, 0);
        CHECK(p.error.kind == K::protocol && p.error.hard);
        const auto big = icmp_about<Ipv6Family>(syn, icmpv6::packet_too_big, 0, 1400);
        CHECK(big.error.kind == K::mtu && big.error.mtu == 1400);
        const auto odd = icmp_about<Ipv6Family>(syn, icmpv6::unreachable, 9);
        CHECK(odd.error.kind == K::protocol && !odd.error.hard);
    }
    // The classifier's IPv4 table (Linux icmp_err_convert).
    const std::array<std::pair<K, bool>, 16> table{
        {{K::network_unreachable, false},
         {K::host_unreachable, false},
         {K::refused, true},
         {K::refused, true},
         {K::mtu, false},
         {K::host_unreachable, false},
         {K::network_unreachable, true},
         {K::host_unreachable, true},
         {K::host_unreachable, true},
         {K::network_unreachable, true},
         {K::host_unreachable, true},
         {K::network_unreachable, false},
         {K::host_unreachable, false},
         {K::host_unreachable, true},
         {K::host_unreachable, true},
         {K::host_unreachable, true}}
    };
    for (u8 code = 0; code < table.size(); ++code)
    {
        const auto e = classify_icmp_error<Ipv4Family>(Icmp{icmpv4::unreachable, code, 0, {}, {}});
        CHECK(e.kind == table[code].first && e.hard == table[code].second);
    }
    CHECK(classify_icmp_error<Ipv4Family>(Icmp{icmpv4::echo_reply, 0, 0, {}, {}}).kind == K::none);
}

void persist_recovery()
{
    Big c;
    establish(c);
    CHECK(c.write(pattern(4096)));
    std::deque<Packet> store;
    CHECK(burst(c, 101, store).size() == 4);
    for (int i = 0; i < 3; ++i)
    {
        input(c, ack(iss + 1), 102);
    }
    CHECK(c.snapshot().recovering);
    take(c, 102);
    input(c, ack(iss + 1, 0), 103);
    input(c, ack(iss + 537, 80), 104);
    auto resumed = burst(c, 104, store);
    CHECK(resumed.size() == 1 && resumed.front().payload.size() == 80);
    CHECK(resumed.front().fields.sequence == iss + 537 && !c.snapshot().recovering);
    CHECK(c.snapshot().retransmit_deadline == 104 + c.snapshot().rto_ms);
    input(c, ack(iss + 537, 20), 105);
    CHECK(seen(take(c, c.snapshot().retransmit_deadline)).payload.size() == 20);

    // Only the first 80 bytes have rejoined the flight when credit grows.
    Big r;
    establish(r);
    CHECK(r.write(pattern(4096)));
    CHECK(burst(r, 101, store).size() == 4);
    input(r, ack(iss + 1, 0), 102);
    input(r, ack(iss + 1, 80), 103);
    CHECK(seen(take(r, 103)).payload.size() == 80);
    for (int i = 0; i < 4; ++i)
    {
        input(r, ack(iss + 1, 1200), 104);
    }
    CHECK(r.snapshot().recovering);
    u32 cursor = iss + 1;
    for (auto packet : burst(r, 104, store))
    {
        CHECK(packet.fields.sequence == cursor);
        cursor += packet.payload.size();
    }
    CHECK(cursor == iss + 1201);
}

void probe_window()
{
    Connection<16384, 16384, 1460> c;
    establish(c, 0);
    auto data = pattern(16384);
    u32 seq = irs + 1;
    const auto send = [&](u32 n)
    {
        input(c, peer({0, 0, seq, iss + 1, tcp_ack, 0}, Bytes{data}.first(n)), 101);
        seq += n;
    };
    for (int i = 0; i < 10; ++i)
    {
        send(1460);
    }
    send(324);
    CHECK(seen(take(c, 101)).fields.window == 1460);
    CHECK(c.read(std::span{data}.first(1460)).value() == 1460);
    CHECK(c.write(pattern(1)) && !next(c, 101));
    auto probe = seen(take(c, 1101));
    CHECK(probe.payload.size() == 1 && probe.fields.window == 2920);
    for (u32 size : {1000, 1000, 920})
    {
        input(c, peer({0, 0, seq, iss + 1, tcp_ack, 0}, Bytes{data}.first(size)), 1102);
        seq += size;
        CHECK(c.snapshot().receive_next == seq);
    }
}

// Plain sender ledger: one lost ACK, then a late report during a local outage.
void route_ledger()
{
    constexpr u64 retry[]{0, 1, 1001, 3001, 7001, 15001, 31001, 63001, 123001};
    u32 seed = 0x5ac90u;
    const auto draw = [&] { return seed = seed * 1664525u + 1013904223u; };
    for (unsigned run = 0; run < 512; ++run)
    {
        Big c;
        establish(c);
        const u32 sent = 2 + draw() % 500;
        CHECK(c.write(pattern(sent)).value() == sent);
        CHECK(take(c, 101).parsed().payload.size() == sent);
        const u64 start = 1101;
        const unsigned failures = 2 + (draw() >> 16) % 7;
        const auto attempt = [&](u64 now, bool up)
        {
            Packet p;
            auto plan = c.prepare(p.bytes, now);
            CHECK(plan && plan.value());
            p.length = plan.value()->length;
            CHECK(c.complete_transmit(plan.value()->token, up, now, !up));
            return p;
        };
        for (unsigned i = 0; i < failures; ++i)
        {
            attempt(start + retry[i], false);
            CHECK(c.snapshot().failure == Failure::none);
        }
        const auto mode = (draw() >> 16) % 6;
        // A partial ACK restarts the wire timer. Leave one RTO before the next retry.
        const auto gap = retry[failures] - retry[failures - 1];
        const auto report = start + retry[failures - 1] + draw() % (mode ? gap : gap - 999);
        const u32 accepted = mode == 0 ? 1 + draw() % (sent - 1) : sent;
        const bool queued = mode == 1, closing = mode == 2, owes_ack = mode == 3;
        if (queued)
        {
            CHECK(c.write(pattern(10)));
        }
        if (closing)
        {
            CHECK(c.shutdown_write());
        }
        if (owes_ack)
        {
            input(c, peer({0, 0, irs + 1, iss + 1, tcp_ack, 60000}, pattern(1)), report);
        }
        input(c, peer({0, 0, irs + 1 + owes_ack, iss + 1 + accepted, tcp_ack, 60000}), report);
        CHECK(c.snapshot().send_buffered == sent - accepted + (queued ? 10 : 0));
        if (accepted < sent || queued || closing || owes_ack)
        {
            // Partial progress cannot buy another budget on a dead route.
            for (unsigned i = failures; i < std::size(retry); ++i)
            {
                CHECK(!next(c, start + retry[i] - 1));
                CHECK(c.snapshot().failure == Failure::none);
                const auto packet = attempt(start + retry[i], false);
                const auto segment = packet.parsed();
                CHECK(segment.fields.sequence == iss + 1 + accepted);
                CHECK(segment.fields.acknowledgment == irs + 1 + owes_ack);
                CHECK(bool(segment.fields.flags & tcp_fin) == closing);
                CHECK(segment.payload.size() == sent - accepted + (queued ? 10 : 0));
            }
            CHECK(c.snapshot().failure == Failure::network_unreachable);
        }
        else
        {
            CHECK(c.write(pattern(1)));
            const bool recovered = mode == 4;
            CHECK(attempt(report, recovered).parsed().payload.size() == 1);
            if (!recovered)
            {
                attempt(report + 1, true);
            }
            CHECK(c.snapshot().state == State::established && c.snapshot().failure == Failure::none);
            CHECK(c.snapshot().send_next == iss + 2 + sent);
        }
    }
}

void route_failure()
{
    auto fail = [](auto& c, u64 now)
    {
        Packet packet;
        auto plan = c.prepare(packet.bytes, now);
        CHECK(plan && plan.value());
        CHECK(c.complete_transmit(plan.value()->token, false, now, true));
        CHECK(!next(c, now));
    };
    auto exhaust = [&](auto& c, u64 now)
    {
        fail(c, now);
        for (u64 delay : {1, 1000, 2000, 4000, 8000, 16000, 32000, 60000})
        {
            now += delay;
            CHECK(c.next_deadline() == now);
            CHECK(!next(c, now - 1));
            fail(c, now);
            CHECK(!c.snapshot().retransmissions);
        }
    };
    for (bool fin : {false, true})
    {
        Big c;
        establish(c, 0);
        if (fin)
        {
            CHECK(c.shutdown_write());
        }
        else
        {
            CHECK(c.write(pattern(3)));
        }
        CHECK(!next(c, 101));
        exhaust(c, 1101);
        CHECK(c.snapshot().failure == Failure::network_unreachable && c.snapshot().error_pending);
    }
    Big a, b;
    CHECK(a.active_open(left, right, iss, 0) && b.passive_open(right, irs, 0));
    fail(a, 0);
    CHECK(!a.snapshot().flight && a.snapshot().send_next == iss);
    input(b, take(a, 1), 1);
    exhaust(b, 2);
    CHECK(b.snapshot().state == State::listen && !b.snapshot().listener_armed);

    Big active, listener;
    CHECK(active.active_open(left, right, iss, 0));
    exhaust(active, 0);
    CHECK(active.snapshot().failure == Failure::network_unreachable);
    CHECK(listener.passive_open(left, iss, 0));
    input(listener, ack(irs), 1);
    fail(listener, 1);
    CHECK(!next(listener, 60001) && listener.snapshot().listener_armed);

    Big orphan;
    establish(orphan);
    CHECK(orphan.shutdown_write());
    take(orphan, 101);
    input(orphan, ack(iss + 2), 102);
    CHECK(orphan.orphan(103));
    CHECK(orphan.next_deadline() == 103 + Big::fin_timeout_ms);

    Big closing;
    establish(closing);
    CHECK(closing.shutdown_write());
    CHECK(seen(take(closing, 101)).fields.flags & tcp_fin);
    input(closing, peer({0, 0, irs + 1, iss + 2, tcp_ack | tcp_fin, 60000}), 102);
    const auto until = closing.snapshot().time_wait_deadline;
    CHECK(until == 102 + 2 * Big::msl_ms);
    exhaust(closing, 102);
    CHECK(closing.next_deadline() == until);
    CHECK(!next(closing, until - 1) && closing.snapshot().state == State::time_wait);
    CHECK(closing.tick(until) && closing.snapshot().state == State::closed);

    Big c;
    establish(c);
    CHECK(c.write(pattern(3)));
    fail(c, 101);
    CHECK(!c.snapshot().flight && c.snapshot().send_next == iss + 1);
    fail(c, 102);
    CHECK(!next(c, 103));
    CHECK(seen(take(c, 1102)).payload.size() == 3);
    input(c, peer({0, 0, irs + 1, iss + 4, tcp_ack, 4096}, pattern(1)), 1103);
    fail(c, 1103);
    CHECK(seen(take(c, 1104)).fields.acknowledgment == irs + 2);
}

// Full duplex FIFO, 25 ms propagation each way, 100 Mbit/s including IP headers.
void delayed_path()
{
    using ok::net::NativeTcpStreamService;
    NativeTcpStreamService service{TableIdentity{83}};
    HostedTcpStorage storage{service};
    // The two model hosts have independent growth budgets.
    auto listener = service.open(ok::net::Family::ipv4, 7);
    auto client = service.open(ok::net::Family::ipv4, 8);
    CHECK(listener && client);
    CHECK(service.bind(listener.value(), right));
    CHECK(service.listen(listener.value(), 1));
    CHECK(service.bind(client.value(), left));
    CHECK(service.connect(client.value(), right, 0xffff0000, 0));
    auto& table = service.endpoints();
    auto source = [](Endpoint, Endpoint) -> Result<u32> { return 300; };

    struct Delivery
    {
        Packet packet{};
        u64 due{};
    };

    std::deque<Delivery> link[2];
    u64 free_at[2]{};
    std::optional<ok::net::TcpStreamHandle> child;
    const auto bytes = pattern(65536);
    std::array<std::byte, 4096> output{};
    usize sent{}, received{}, warm{};
    constexpr u64 ms = 1000000;
    for (u64 at = 0; at < 10000 * ms;)
    {
        const u64 now = at / ms;
        for (auto& queue : link)
        {
            if (!queue.empty() && queue.front().due == at)
            {
                auto result = table.ingest(queue.front().packet.view(), now, source);
                CHECK(result && result.value().matched && !result.value().dropped);
                queue.pop_front();
            }
        }
        if (!child && service.readiness(listener.value()).value().accept_count)
        {
            auto accepted = service.accept(listener.value());
            CHECK(accepted);
            child = accepted.value();
        }
        if (child)
        {
            while (service.readiness(*child).value().readable_bytes)
            {
                auto n = service.read(*child, output);
                CHECK(n && n.value());
                for (usize i = 0; i < n.value(); ++i)
                {
                    CHECK(output[i] == bytes[(received + i) % bytes.size()]);
                }
                received += n.value();
            }
        }
        while (service.readiness(client.value()).value().writable_bytes)
        {
            auto n = service.write(client.value(), Bytes{bytes}.subspan(sent % bytes.size()));
            CHECK(n && n.value());
            sent += n.value();
        }
        for (;;)
        {
            Packet p;
            auto result = table.prepare(p.bytes, now);
            CHECK(result);
            if (!result.value())
            {
                break;
            }
            p.length = result.value()->length;
            CHECK(table.complete(result.value()->ticket, true, now));
            const usize dir = p.parsed().fields.source_port == left.port ? 0 : 1;
            free_at[dir] = std::max(at, free_at[dir]) + p.length * 80;
            link[dir].push_back({p, free_at[dir] + 25 * ms});
        }
        if (now < 2000)
        {
            warm = received;
        }
        at = (now + 1) * ms;
        for (const auto& queue : link)
        {
            if (!queue.empty())
            {
                at = std::min(at, queue.front().due);
            }
        }
    }
    std::printf(
        "TCP path 50 ms 100 Mbit/s: %zu bytes in 8 s after 2 s warmup, %.3f Mbit/s, service %zu bytes\n",
        received - warm,
        (received - warm) / 1e6,
        sizeof(service)
    );
    CHECK(received - warm > 85000000);
    CHECK(service.buffer_size(client.value(), true).value() == buffer_limit);
    CHECK(child && service.buffer_size(*child, false).value() == buffer_limit);
}

int main()
{
    minimum_mss();
    missing_mtu_feedback();
    half_open();
    restore_buffers();
    partial_restore();
    growth_owners();
    idle_buffers();
    local_restore();
    local_restore(0);
    local_restore(1000);
    local_restore(200000);
    time_wait_reader();
    growth_reserve();
    memory_reclaim();
    listener_buffers();
    buffer_pressure();
    scaled_windows();
    sack_reports();
    selective_recovery();
    delayed_path();
    persist_recovery();
    probe_window();
    route_failure();
    route_ledger();
    acknowledgments();
    wrapped_copy();
    slow_start_and_peer_window();
    fast_retransmit_and_recovery();
    timeout_goes_back();
    reassembly();
    simultaneous_probes();
    persist_shrink();
    persist_deadlines();
    stale_window();
    fin_window();
    fin_persist();
    responsive_zero_window();
    zero_window_probe();
    lossy_transfer(1, 0, left, right);
    for (u32 seed = 2; seed < 12; ++seed)
    {
        lossy_transfer(seed, 10, left, right);
    }
    lossy_transfer(99, 25, left, right);
    for (u32 seed = 20; seed < 24; ++seed)
    {
        lossy_transfer(seed, 10, left6, right6);
    }
    ipv6_endpoints();
    icmp_errors();
    std::printf("PASS tcp window scope=model checks=%zu\n", checks);
}

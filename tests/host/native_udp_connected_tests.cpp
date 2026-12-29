// Serialized endpoint association models only; no syscall, guest or NIC execution.
#include "ok/net/native_udp.hpp"

#include <cstdio>
#include <cstdlib>
#include <type_traits>
using namespace ok;
using namespace ok::net;

namespace
{
usize checks{};
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "UDP_CONNECTED_FAIL line=%d checks=%zu: %s\n", __LINE__, checks, #x);                 \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)
static_assert(std::is_trivially_copyable_v<NativeUdpPeerSnapshot>);
constexpr NativeUdpLink link{{2, 1, 2, 3, 4, 5}, {2, 6, 7, 8, 9, 10}, {192, 0, 2, 2}, {192, 0, 2, 1}};
constexpr std::array<std::byte, 1> payload{std::byte{'q'}};
std::array<std::byte, NativeUdpService::frame_capacity> packet{}, reply{};

Result<NativeUdpFrame> ingress(NativeUdpService& service, u16 local, u16 source, wire::Ipv4 source_ip = link.peer_ip)
{
    auto built =
        wire::build_udp(std::span(packet).subspan(14), source_ip, link.local_ip, source, local, 1, 64, payload);
    CHECK(built);
    for (usize i = 0; i < 6; ++i)
    {
        packet[i] = std::byte{link.local_mac[i]};
        packet[6 + i] = std::byte{link.peer_mac[i]};
    }
    wire::be16(packet, 12, 0x0800);
    return service.ingest({packet.data(), 14 + built.value()}, reply);
}

void snapshot(const NativeUdpService& service, u32 endpoint, NativeUdpPeerSnapshot expected)
{
    const auto before = service.readiness(endpoint);
    CHECK(before);
    const auto binding = service.binding(endpoint);
    CHECK(binding);
    const auto drops = service.dropped_frames();
    for (usize i = 0; i < 8; ++i)
    {
        auto peer = service.peer(endpoint);
        CHECK(peer);
        CHECK(peer.value() == expected);
    }
    auto after = service.readiness(endpoint);
    CHECK(after);
    CHECK(
        after.value().sequence == before.value().sequence
        && after.value().queued_datagrams == before.value().queued_datagrams
    );
    CHECK(service.binding(endpoint).value() == binding.value() && service.dropped_frames() == drops);
}

void bindings()
{
    NativeUdpService service;
    auto socket = service.open();
    CHECK(socket);
    snapshot(service, socket.value(), {});
    CHECK(service.connect(socket.value(), link.peer_ip, 40000).code() == StatusCode::not_initialized);
    CHECK(service.disconnect(socket.value()).code() == StatusCode::not_initialized);
    CHECK(service.configure(link));
    for (usize mode = 0; mode < 5; ++mode)
    {
        const auto endpoint = socket.value();
        if (mode == 1)
        {
            CHECK(service.bind(endpoint, {}, 40001));
        }
        if (mode == 2)
        {
            CHECK(service.bind(endpoint, link.local_ip, 40002));
        }
        if (mode == 3)
        {
            CHECK(service.bind_ephemeral(endpoint, link.local_ip));
        }
        if (mode == 4)
        {
            CHECK(service.bind_ephemeral(endpoint, {}));
        }
        const auto original = service.binding(endpoint).value();
        CHECK(service.connect(endpoint, link.peer_ip, 0));
        const auto selected = service.binding(endpoint).value();
        CHECK(selected.bound && selected.address == link.local_ip && selected.port >= 1024);
        if (original.bound)
        {
            CHECK(selected.port == original.port);
        }
        snapshot(service, endpoint, {true, link.peer_ip, 0});
        CHECK(!service.connect(endpoint, link.local_ip, 41000));
        snapshot(service, endpoint, {true, link.peer_ip, 0});
        CHECK(service.binding(endpoint).value() == selected);
        CHECK(service.connect(endpoint, link.peer_ip, 41000));
        snapshot(service, endpoint, {true, link.peer_ip, 41000});
        CHECK(service.binding(endpoint).value() == selected);
        CHECK(service.disconnect(endpoint));
        CHECK(service.disconnect(endpoint));
        snapshot(service, endpoint, {});
        const bool port_locked = mode == 1 || mode == 2, address_locked = mode == 2 || mode == 3;
        CHECK(
            (service.binding(endpoint).value()
             == NativeUdpBindingSnapshot{
                 port_locked,
                 address_locked ? link.local_ip : wire::Ipv4{},
                 port_locked ? original.port : u16{0}
             })
        );
        CHECK(service.autobind(endpoint));
        CHECK(service.binding(endpoint).value().address == (address_locked ? link.local_ip : wire::Ipv4{}));
        CHECK(service.close(endpoint));
        CHECK(service.peer(endpoint).status().code() == StatusCode::bad_descriptor);
        CHECK(service.connect(endpoint, link.peer_ip, 1).code() == StatusCode::bad_descriptor);
        CHECK(service.disconnect(endpoint).code() == StatusCode::bad_descriptor);
        socket = service.open();
        CHECK(socket);
        CHECK(socket.value() != endpoint);
    }
    CHECK(service.close(socket.value()));
    CHECK(service.active_sockets() == 0);
}

void local_datagrams()
{
    NativeUdpService service;
    const IpAddress a{127, 23, 0, 2}, b{127, 23, 0, 3};
    const auto server = service.open(), other = service.open(), client = service.open();
    CHECK(server && other && client);
    CHECK(service.bind(server.value(), a, 8000));
    CHECK(service.bind(other.value(), b, 8000));
    CHECK(service.connect(client.value(), b, 8000));
    CHECK(service.readiness(client.value()).value().local_writable);
    const auto sent = service.build_datagram(client.value(), b, 8000, payload, {});
    CHECK(sent && !sent.value());
    CHECK(!service.peek(server.value()));
    const auto datagram = service.peek(other.value());
    CHECK(datagram && datagram.value().source == (IpAddress{127, 0, 0, 1}));
    CHECK(datagram.value().source_port >= 49152);
    CHECK(service.build_datagram(other.value(), datagram.value().source, datagram.value().source_port, payload, {}));
    CHECK(service.peek(client.value()).value().source == b);
    CHECK(service.disconnect(client.value()));
    CHECK(!service.binding(client.value()).value().bound);
}

void exchange_slots()
{
    NativeUdpService service;
    const IpAddress local{127, 0, 0, 1};
    const auto sender = service.open().value(), reader = service.open().value();
    CHECK(service.bind(reader, local, 8000));
    NativeUdpService::Transfer::Buffer scratch{}, nested{};
    for (usize i = 0; i < 300; ++i)
    {
        const std::byte* sent{};
        {
            NativeUdpService::Transfer tx(service, scratch);
            auto data = tx.send_buffer().first(64);
            sent = data.data();
            data[63] = std::byte{static_cast<u8>(i)};
            CHECK(!tx.send(sender, local, 8000, NativeUdpService::datagram_capacity + 1, {}));
            CHECK(tx.send(sender, local, 8000, data.size(), {}));
            CHECK(service.peek(reader).value().payload.data() == sent);
        }
        NativeUdpService::Transfer rx(service, scratch);
        const auto packet = rx.receive(reader, false);
        CHECK(packet && packet.value().payload.data() == sent && !service.peek(reader));
        NativeUdpService::Transfer other(service, nested);
        CHECK(other.send_buffer().data() == nested.data());
        CHECK(other.send(sender, local, 8000, nested.size(), {}).status().code() == StatusCode::ok);
        CHECK(service.consume(reader));
        CHECK(packet.value().payload[63] == std::byte{static_cast<u8>(i)});
    }
}

void wildcard_reservation()
{
    NativeUdpService service;
    CHECK(service.configure(link));
    const auto first = service.open().value(), second = service.open().value();
    const IpAddress alias{127, 0, 0, 2};
    CHECK(service.bind(first, {}, 8000));
    CHECK(service.connect(first, alias, 8001));
    CHECK(service.binding(first).value().address == (IpAddress{127, 0, 0, 1}));
    CHECK(service.bind(second, alias, 8000).code() == StatusCode::already_exists);
    CHECK(service.connect(first, link.peer_ip, 8001));
    CHECK(service.binding(first).value().address == link.local_ip);
    CHECK(service.bind(second, alias, 8000).code() == StatusCode::already_exists);
    CHECK(service.disconnect(first));
    CHECK((service.binding(first).value() == NativeUdpBindingSnapshot{true, {}, 8000}));
    CHECK(service.bind(second, alias, 8000).code() == StatusCode::already_exists);
    CHECK(service.close(first));
    CHECK(service.bind(second, alias, 8000));

    const auto implicit = service.open();
    CHECK(implicit);
    CHECK(service.build_datagram(implicit.value(), link.peer_ip, 8001, payload, packet));
    CHECK(service.binding(implicit.value()).value().address == link.local_ip);
    CHECK(service.disconnect(implicit.value()));
    CHECK(service.binding(implicit.value()).value() == NativeUdpBindingSnapshot{});
}

void shared_port()
{
    const IpAddress alias{127, 0, 0, 2};
    for (bool local_first : {true, false})
    {
        EthernetInterface nic;
        NativeUdpService service;
        CHECK(service.attach_interface(nic));
        CHECK(service.configure(link));
        const auto first = service.open().value(), second = service.open().value();
        const auto local = local_first ? first : second, external = local_first ? second : first;
        CHECK(service.bind(first, local_first ? alias : IpAddress{link.local_ip}, 8000));
        CHECK(service.bind(second, local_first ? IpAddress{link.local_ip} : alias, 8000));
        const auto v6 = service.open(Family::ipv6).value();
        CHECK(service.bind(v6, wire::Ipv6{}, 8000));
        const auto sender = service.open().value();
        CHECK(!service.bind(sender, {}, 8000));
        CHECK(!service.bind(sender, link.local_ip, 8000));
        CHECK(service.build_datagram(sender, alias, 8000, payload, {}));
        CHECK(service.peek(local) && !service.peek(external));
        CHECK(ingress(service, 8000, 9000).value().queued_handle == external);
        CHECK(service.peek(external).value().source == link.peer_ip);
        CHECK(!service.peek(v6) && !service.dropped_frames());
    }
    NativeUdpService service;
    CHECK(service.configure(link));
    const auto local = service.open(), external = service.open();
    CHECK(local && external);
    CHECK(service.bind(local.value(), alias, 49152));
    CHECK(service.bind_ephemeral(external.value(), link.local_ip));
    CHECK(service.binding(external.value()).value().port == 49152);
}

void writable_changes()
{
    NativeUdpService service;
    CHECK(service.configure(link));
    const IpAddress local{127, 0, 0, 1};
    const auto endpoint = service.open().value();
    auto change = [&](u32 handle, bool writable, u64 sequence)
    {
        const auto ready = service.readiness(handle).value();
        CHECK(ready.local_writable == writable && ready.sequence == sequence);
        CHECK(service.changed_slot(handle & 255));
        CHECK(service.take_changed([&](u32 changed) { CHECK(changed == handle); }) == 1);
        CHECK(!service.changed_slot(handle & 255));
    };
    CHECK(service.bind(endpoint, {}, 8000));
    CHECK(service.connect(endpoint, local, 9000));
    change(endpoint, true, 1);
    CHECK(service.connect(endpoint, local, 9001));
    CHECK(service.readiness(endpoint).value().sequence == 1 && !service.changed_slot(endpoint & 255));
    CHECK(service.disconnect(endpoint));
    change(endpoint, false, 2);
    const auto bound = service.open().value(), ephemeral = service.open().value();
    CHECK(service.bind(bound, local, 8001));
    change(bound, true, 3);
    CHECK(service.bind_ephemeral(ephemeral, local));
    change(ephemeral, true, 4);
    CHECK(service.connect(ephemeral, local, 9000));
    CHECK(service.disconnect(ephemeral));
    CHECK(service.binding(ephemeral).value().address == local);
    CHECK(service.readiness(ephemeral).value().sequence == 4);
}

void queue_and_wire()
{
    NativeUdpService service;
    CHECK(service.configure(link));
    auto socket = service.open();
    CHECK(socket);
    const auto endpoint = socket.value();
    CHECK(service.bind(endpoint, {}, 40000));
    CHECK(ingress(service, 40000, 40001).value().kind == NativeUdpFrameKind::udp_queued);
    const auto before = service.readiness(endpoint).value();
    CHECK(service.connect(endpoint, link.peer_ip, 40002));
    CHECK(service.readiness(endpoint).value().sequence == before.sequence);
    CHECK(service.peek(endpoint).value().source_port == 40001); // Already admitted queue is preserved.
    CHECK(ingress(service, 40000, 40001).value().kind == NativeUdpFrameKind::dropped);
    CHECK(service.readiness(endpoint).value().sequence == before.sequence);
    CHECK(ingress(service, 40000, 40002).value().kind == NativeUdpFrameKind::udp_queued);
    for (usize i = 2; i < NativeUdpService::burst_capacity; ++i)
    {
        CHECK(ingress(service, 40000, 40002).value().kind == NativeUdpFrameKind::udp_queued);
    }
    const auto full = service.readiness(endpoint).value();
    CHECK(full.queued_datagrams == NativeUdpService::burst_capacity);
    const auto drops = service.dropped_frames();
    CHECK(ingress(service, 40000, 40003).value().kind == NativeUdpFrameKind::dropped);
    CHECK(ingress(service, 40000, 40002).value().kind == NativeUdpFrameKind::dropped);
    CHECK(service.dropped_frames() == drops + 2 && service.readiness(endpoint).value().sequence == full.sequence);
    CHECK(service.consume(endpoint));
    for (usize i = 1; i < full.queued_datagrams; ++i)
    {
        CHECK(service.peek(endpoint).value().source_port == 40002);
        CHECK(service.consume(endpoint));
    }
    CHECK(service.connect(endpoint, link.peer_ip, 0));
    CHECK(ingress(service, 40000, 0).value().kind == NativeUdpFrameKind::udp_queued);
    CHECK(ingress(service, 40000, 65535).value().kind == NativeUdpFrameKind::udp_queued);
    CHECK(service.peek(endpoint).value().source_port == 0);
    CHECK(service.connect(endpoint, link.peer_ip, 40002));
    CHECK(service.peek(endpoint).value().source_port == 0); // A transition does not refilter admitted bytes.
    CHECK(service.consume(endpoint));
    CHECK(service.peek(endpoint).value().source_port == 65535);
    CHECK(service.consume(endpoint));
    const auto constrained = service.readiness(endpoint).value();
    CHECK(ingress(service, 40000, 0).value().kind == NativeUdpFrameKind::dropped);
    CHECK(ingress(service, 40000, 65535).value().kind == NativeUdpFrameKind::dropped);
    CHECK(service.readiness(endpoint).value().sequence == constrained.sequence);
    CHECK(ingress(service, 40000, 40002).value().kind == NativeUdpFrameKind::udp_queued);
    CHECK(service.consume(endpoint));
    CHECK(service.connect(endpoint, link.peer_ip, 0));
    CHECK(ingress(service, 40000, 0).value().kind == NativeUdpFrameKind::udp_queued);
    CHECK(ingress(service, 40000, 65535).value().kind == NativeUdpFrameKind::udp_queued);
    const auto zero = service.binding(endpoint).value();
    const auto built_zero = service.build_datagram(endpoint, link.peer_ip, 0, payload, packet);
    CHECK(built_zero);
    const auto zero_ip = wire::ipv4({packet.data() + 14, built_zero.value() - 14});
    CHECK(zero_ip);
    CHECK(wire::be16(zero_ip.value().payload, 0) == zero.port && wire::be16(zero_ip.value().payload, 2) == 0);
    CHECK(
        wire::sum(
            zero_ip.value().payload,
            wire::pseudo_sum(link.local_ip, link.peer_ip, 17, static_cast<u16>(zero_ip.value().payload.size()))
        )
        == 0xffffu
    );
    CHECK(service.binding(endpoint).value() == zero);
    snapshot(service, endpoint, {true, link.peer_ip, 0});
    CHECK(service.build_datagram(endpoint, link.peer_ip, 42000, {}, packet));
    snapshot(service, endpoint, {true, link.peer_ip, 0});
    CHECK(service.disconnect(endpoint));
    CHECK(service.peek(endpoint).value().source_port == 0);
    CHECK(service.consume(endpoint));
    CHECK(service.peek(endpoint).value().source_port == 65535);
    CHECK(service.consume(endpoint));
    const auto empty = service.readiness(endpoint).value();
    CHECK(ingress(service, 40000, 40001, {192, 0, 2, 3}).value().kind == NativeUdpFrameKind::dropped);
    CHECK(service.readiness(endpoint).value().sequence == empty.sequence);
    // A zero-destination outgoing packet cannot enter a local receive queue.
    const auto zero_built =
        wire::build_udp(std::span(packet).subspan(14), link.peer_ip, link.local_ip, 0, 0, 1, 64, {});
    CHECK(zero_built);
    for (usize i = 0; i < 6; ++i)
    {
        packet[i] = std::byte{link.local_mac[i]};
        packet[6 + i] = std::byte{link.peer_mac[i]};
    }
    const auto zero_parsed = wire::ipv4({packet.data() + 14, zero_built.value()});
    CHECK(zero_parsed);
    CHECK(wire::udp(zero_parsed.value()).status().code() == StatusCode::invalid_argument);
    CHECK(service.ingest({packet.data(), 14 + zero_built.value()}, packet).value().kind == NativeUdpFrameKind::dropped);
    CHECK(service.close(endpoint));
}

void terminal()
{
    NativeUdpService service{NativeUdpReadinessCapacity{1}};
    CHECK(service.configure(link));
    auto socket = service.open();
    CHECK(socket);
    const auto endpoint = socket.value();
    CHECK(service.bind(endpoint, {}, 40000));
    CHECK(service.connect(endpoint, link.peer_ip, 40001));
    CHECK(ingress(service, 40000, 40001));
    CHECK(service.consume(endpoint)); // Draining advances past the capacity and enters terminal state.
    CHECK(service.readiness(endpoint).value().terminal);
    snapshot(service, endpoint, {true, link.peer_ip, 40001});
    CHECK(service.connect(endpoint, link.peer_ip, 0).code() == StatusCode::io_error);
    CHECK(service.disconnect(endpoint).code() == StatusCode::io_error);
    CHECK(service.autobind(endpoint).code() == StatusCode::io_error);
    CHECK(service.close(endpoint));
}
} // namespace

int main()
{
    bindings();
    local_datagrams();
    exchange_slots();
    wildcard_reservation();
    shared_port();
    writable_changes();
    queue_and_wire();
    terminal();
    std::printf("NATIVE_UDP_CONNECTED_MODEL_PASS checks=%zu hosted=1 guest=0 nic=0\n", checks);
}

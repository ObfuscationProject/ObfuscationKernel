// Runtime IPv4 configuration of the Ethernet interface and the UDP paths a
// DHCP client needs (broadcast with SO_BROADCAST, the 0.0.0.0 source, limited
// broadcast receive on an unconfigured link, privileged ports left to the
// system call layer). Model only: no NIC, guest or system call executes here.
#include <ok/abi/linux_udp_control.hpp>
#include <ok/abi/linux_unix_rights.hpp>
#include <ok/net/native_tcp_stream.hpp>
#include <ok/net/native_udp.hpp>

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ok;
namespace wire = ok::net::wire;
using net::IpAddress;

namespace
{
usize checks{};
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "NET_INTERFACE_CONFIG_FAIL line=%d check=%zu: %s\n", __LINE__, checks, #__VA_ARGS__); \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

const wire::Mac self_mac{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, server_mac{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
const wire::Ipv4 lease{192, 0, 2, 50}, server{192, 0, 2, 1}, limited{255, 255, 255, 255};
const std::array<std::byte, 4> payload{std::byte{'d'}, std::byte{'h'}, std::byte{'c'}, std::byte{'p'}};

// A complete Ethernet frame holding an IPv4 UDP datagram.
std::vector<std::byte> frame4(
    const wire::Mac& destination_mac,
    const wire::Ipv4& source,
    const wire::Ipv4& destination,
    u16 source_port,
    u16 port
)
{
    std::vector<std::byte> out(128);
    auto n = wire::build_udp(std::span{out}.subspan(14), source, destination, source_port, port, 9, 64, payload);
    CHECK(n);
    CHECK(wire::build_ethernet(out, destination_mac, server_mac, wire::ethertype_ipv4, n.value()));
    out.resize(14 + n.value() < 60 ? 60 : 14 + n.value());
    return out;
}

// Interface mode with IPv6 only: an image that acquires IPv4 by DHCP.
struct Unconfigured
{
    net::EthernetInterface nic{};
    net::NativeUdpService udp{};

    Unconfigured()
    {
        CHECK(udp.attach_interface(nic));
        CHECK(udp.configure(net::InterfaceConfig{self_mac, 1500, {}, true}));
        CHECK(nic.configured() && nic.up() && !nic.ipv4_address() && nic.routes4().size() == 0);
        CHECK(nic.tick(0) && nic.control());
        nic.pop_control();
        CHECK(nic.tick(1000));
        while (nic.control())
        {
            nic.pop_control();
        }
    }
};

// The built frame's Ethernet destination and IPv4 source.
struct Sent
{
    wire::Mac destination{};
    wire::Ipv4 source{}, target{};
    u16 port{};
};

Sent sent(std::span<const std::byte> frame)
{
    auto eth = wire::ethernet(frame);
    CHECK(eth);
    auto ip = wire::ipv4(eth.value().payload);
    CHECK(ip);
    auto datagram = wire::udp(ip.value());
    CHECK(datagram && datagram.value().checksum_present);
    return {eth.value().destination, ip.value().source, ip.value().destination, datagram.value().destination_port};
}

void dhcp_transport()
{
    Unconfigured f;
    auto client = f.udp.open();
    CHECK(client);
    // The service leaves port privilege to the caller (bind as root).
    CHECK(f.udp.bind(client.value(), IpAddress{}, 68));
    std::array<std::byte, net::NativeUdpService::frame_capacity> out{};
    // Without SO_BROADCAST a broadcast is denied (EACCES); no unicast route exists.
    CHECK(f.udp.route(IpAddress{limited}) == net::NativeUdpRoute::broadcast);
    CHECK(f.udp.route(IpAddress{server}) == net::NativeUdpRoute::unreachable);
    CHECK(
        f.udp.build_datagram(client.value(), IpAddress{limited}, 67, payload, out).status().code() == StatusCode::denied
    );
    CHECK(
        f.udp.build_datagram(client.value(), IpAddress{server}, 67, payload, out).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(f.udp.connect(client.value(), IpAddress{limited}, 67).code() == StatusCode::denied);
    auto options = f.udp.options(client.value());
    CHECK(options && options.value() == net::NativeUdpOptions{});
    options.value().broadcast = true;
    CHECK(f.udp.set_options(client.value(), options.value()));
    CHECK(f.udp.options(client.value()).value().broadcast);
    // DISCOVER: from 0.0.0.0 to the Ethernet broadcast address.
    auto built = f.udp.build_datagram(client.value(), IpAddress{limited}, 67, payload, out);
    CHECK(built && built.value() == 60);
    auto discover = sent({out.data(), built.value()});
    CHECK(
        discover.destination == wire::broadcast_mac && discover.source == wire::Ipv4{} && discover.target == limited
        && discover.port == 67
    );
    // The OFFER is broadcast (the client asked with the BROADCAST flag) and
    // reaches the wildcard socket on port 68.
    auto offer = frame4(wire::broadcast_mac, server, limited, 67, 68);
    auto received = f.nic.receive(offer, 1100);
    CHECK(received.family == net::Delivery::ipv4 && received.multicast);
    auto queued = f.udp.deliver(received.packet);
    CHECK(queued && queued.value().kind == net::NativeUdpFrameKind::udp_queued);
    auto datagram = f.udp.peek(client.value());
    CHECK(
        datagram && datagram.value().source == server && datagram.value().source_port == 67
        && datagram.value().payload.size() == 4
    );
    CHECK(f.udp.consume(client.value()));
    // A unicast to the offered address is filtered before configuration (Linux
    // delivers only to local addresses), so the client needs broadcast replies.
    auto unicast = frame4(self_mac, server, lease, 67, 68);
    CHECK(f.nic.receive(unicast, 1150).family == net::Delivery::none);
    // The lease is applied: address, then the default route.
    CHECK(f.nic.set_ipv4(lease, 24) && f.nic.ipv4_address() == lease && f.nic.routes4().size() == 1);
    CHECK(f.nic.add_route4({}, 0, server, 0) && f.nic.config().ipv4->gateway == server);
    CHECK(f.nic.add_route4({}, 0, server, 0).code() == StatusCode::already_exists);
    CHECK(f.udp.route(IpAddress{server}) == net::NativeUdpRoute::unicast);
    CHECK(f.udp.route(IpAddress{192, 0, 2, 255}) == net::NativeUdpRoute::broadcast);
    CHECK(f.udp.route(IpAddress{198, 51, 100, 7}) == net::NativeUdpRoute::unicast);
    // The wildcard socket now sends from the lease (RENEWING unicast, REBINDING broadcast).
    built = f.udp.build_datagram(client.value(), IpAddress{limited}, 67, payload, out);
    CHECK(built);
    CHECK(sent({out.data(), built.value()}).source == lease);
    built = f.udp.build_datagram(client.value(), IpAddress{192, 0, 2, 255}, 67, payload, out);
    CHECK(built);
    CHECK(sent({out.data(), built.value()}).destination == wire::broadcast_mac);
    // A renewal ACK unicast to the lease reaches the wildcard socket.
    auto ack = frame4(self_mac, server, lease, 67, 68);
    received = f.nic.receive(ack, 1200);
    CHECK(received.family == net::Delivery::ipv4 && !received.multicast);
    queued = f.udp.deliver(received.packet);
    CHECK(queued && queued.value().kind == net::NativeUdpFrameKind::udp_queued);
    CHECK(f.udp.consume(client.value()));
    // A socket bound to the lease keeps it; once the address is replaced
    // its datagrams are EINVAL (Linux: the source is no longer local).
    auto pinned = f.udp.open();
    CHECK(pinned && f.udp.bind(pinned.value(), IpAddress{lease}, 5000));
    CHECK(f.nic.set_ipv4({192, 0, 2, 60}, 24));
    CHECK(f.nic.routes4().size() == 1 && !f.nic.config().ipv4->gateway); // the default route went with the address
    CHECK(
        f.udp.build_datagram(pinned.value(), IpAddress{192, 0, 2, 9}, 9, payload, out).status().code()
        == StatusCode::invalid_argument
    );
    // Released: the address goes, broadcasts leave from 0.0.0.0 again.
    CHECK(f.nic.clear_ipv4() && !f.nic.ipv4_address() && f.nic.routes4().size() == 0);
    built = f.udp.build_datagram(client.value(), IpAddress{limited}, 67, payload, out);
    CHECK(built);
    CHECK(sent({out.data(), built.value()}).source == wire::Ipv4{});
    CHECK(f.udp.route(IpAddress{192, 0, 2, 255}) == net::NativeUdpRoute::unreachable);
}

void runtime_configuration()
{
    Unconfigured f;
    auto& nic = f.nic;
    // Address validity: any prefix 0-32, unicast addresses only.
    CHECK(nic.set_ipv4(lease, 33).code() == StatusCode::invalid_argument);
    CHECK(nic.set_ipv4({224, 0, 0, 1}, 24).code() == StatusCode::invalid_argument);
    CHECK(nic.set_ipv4({127, 0, 0, 1}, 8).code() == StatusCode::invalid_argument);
    CHECK(nic.set_ipv4({0, 0, 0, 0}, 8).code() == StatusCode::invalid_argument);
    // A gateway needs a connected route and must not be the interface itself.
    CHECK(nic.add_route4({}, 0, server, 0).code() == StatusCode::not_found);
    CHECK(nic.set_ipv4(lease, 24));
    CHECK(nic.add_route4({}, 0, lease, 0).code() == StatusCode::invalid_argument);
    CHECK(nic.add_route4({}, 0, wire::Ipv4{10, 0, 0, 1}, 0).code() == StatusCode::not_found);
    CHECK(nic.add_route4({}, 0, server, 5));
    CHECK(nic.add_route4({198, 51, 100, 0}, 24, server, 0));
    CHECK(nic.add_route4({198, 51, 100, 99}, 24, server, 0).code() == StatusCode::already_exists); // masked
    // Routes through a gateway are not gateways for others.
    CHECK(nic.add_route4({203, 0, 113, 0}, 24, wire::Ipv4{198, 51, 100, 1}, 0).code() == StatusCode::not_found);
    CHECK(nic.routes4().size() == 3);
    // Delete matches the gateway and metric when given.
    CHECK(nic.remove_route4({}, 0, wire::Ipv4{192, 0, 2, 9}, std::nullopt).code() == StatusCode::not_found);
    CHECK(nic.remove_route4({}, 0, std::nullopt, 4).code() == StatusCode::not_found);
    CHECK(nic.remove_route4({}, 0, std::nullopt, 5) && !nic.config().ipv4->gateway);
    CHECK(nic.remove_route4({198, 51, 100, 0}, 24, server, std::nullopt));
    CHECK(
        nic.remove_route4({192, 0, 2, 0}, 24, std::nullopt, std::nullopt) && nic.routes4().size() == 0
    ); // connected too
    // The same address and prefix change nothing (routes stay as they are).
    CHECK(nic.set_ipv4(lease, 24) && nic.routes4().size() == 0);
    // A new prefix flushes and reconnects.
    CHECK(nic.set_ipv4(lease, 16) && nic.routes4().size() == 1);
    CHECK(nic.routable(wire::Ipv4{192, 0, 9, 9}) && nic.broadcast(wire::Ipv4{192, 0, 255, 255}));
    // /31 and /32 have no directed broadcast; their highest address is a host.
    CHECK(
        nic.set_ipv4(lease, 31) && !nic.broadcast(wire::Ipv4{192, 0, 2, 51}) && nic.routable(wire::Ipv4{192, 0, 2, 51})
    );
    CHECK(nic.set_ipv4(lease, 32) && !nic.broadcast(lease) && nic.broadcast(limited));
    CHECK(nic.set_ipv4(lease, 24) && nic.add_route4({}, 0, server, 0));
    // Down: receive is filtered, egress refused, IPv4 routes flushed.
    CHECK(nic.set_up(false) && !nic.up() && nic.routes4().size() == 0 && !nic.config().ipv4->gateway);
    CHECK(
        !nic.routable(server) && !nic.broadcast(limited)
        && f.udp.route(IpAddress{limited}) == net::NativeUdpRoute::unreachable
    );
    auto ping = frame4(self_mac, server, lease, 67, 68);
    CHECK(nic.receive(ping, 2000).family == net::Delivery::none);
    std::array<std::byte, 128> raw{};
    auto packet = wire::build_udp(std::span{raw}.subspan(14), lease, server, 1, 2, 1, 64, payload);
    CHECK(packet);
    CHECK(nic.output(raw, packet.value()).status().code() == StatusCode::not_initialized);
    CHECK(nic.add_route4({}, 0, server, 0).code() == StatusCode::not_initialized);
    // Up again: the address keeps its connected route; the gateway does not return.
    CHECK(nic.set_up(true) && nic.up() && nic.routes4().size() == 1 && nic.routable(server));
    CHECK(nic.receive(ping, 2100).family == net::Delivery::ipv4);
    // A source the interface does not hold never leaves; 0.0.0.0 does.
    auto foreign = wire::build_udp(std::span{raw}.subspan(14), wire::Ipv4{192, 0, 2, 2}, server, 1, 2, 1, 64, payload);
    CHECK(foreign);
    CHECK(nic.output(raw, foreign.value()).status().code() == StatusCode::invalid_argument);
    auto anonymous = wire::build_udp(std::span{raw}.subspan(14), wire::Ipv4{}, limited, 68, 67, 1, 64, payload);
    CHECK(anonymous);
    auto framed = nic.output(raw, anonymous.value());
    CHECK(framed && framed.value() == 60);
    // An unbound port on a datagram to a non-local destination is not answered.
    auto elsewhere =
        wire::build_udp(std::span{raw}.subspan(14), server, wire::Ipv4{192, 0, 2, 77}, 67, 68, 1, 64, payload);
    CHECK(elsewhere);
    net::Received stray{net::Delivery::ipv4, wire::protocol_udp, {raw.data() + 14, elsewhere.value()}, false};
    const auto errors = nic.stats().icmp_errors;
    nic.unreachable(stray);
    CHECK(nic.stats().icmp_errors == errors && !nic.control());
    // An unconfigured interface refuses runtime changes.
    net::EthernetInterface idle;
    CHECK(
        idle.set_ipv4(lease, 24).code() == StatusCode::not_initialized
        && idle.set_up(false).code() == StatusCode::not_initialized
    );
    CHECK(!idle.up() && !idle.broadcast(limited));
}

void multi_address()
{
    Unconfigured f;
    auto& nic = f.nic;
    const wire::Ipv4 alias{192, 0, 2, 51}, other{198, 51, 100, 5}, gateway{198, 51, 100, 1}, remote{203, 0, 113, 1};
    CHECK(nic.add_ipv4(lease, 24, {.valid = 4, .preferred = 2}));
    CHECK(nic.add_ipv4(alias, 24, {}, "eth0:1"));
    CHECK(nic.add_ipv4(other, 24) && nic.routes4().size() == 2);
    CHECK(nic.add_route4({}, 0, gateway, 10) && nic.source(remote).value() == other);
    CHECK(nic.source(server).value() == lease && nic.broadcast({198, 51, 100, 255}));
    std::array<std::byte, 1514> frame{};
    net::NativeTcpStreamService tcp{net::tcp::TableIdentity{27}};
    for (auto ip : {lease, alias, other})
    {
        const auto peer = ip == other ? gateway : server;
        auto n = wire::build_arp(std::span{frame}.subspan(14), 1, server_mac, peer, {}, ip);
        CHECK(n && wire::build_ethernet(frame, wire::broadcast_mac, server_mac, wire::ethertype_arp, n.value()));
        CHECK(nic.receive(frame, 1100).family == net::Delivery::control && nic.control());
        auto arp = wire::arp(nic.control()->subspan(14));
        CHECK(arp && arp.value().operation == 2 && arp.value().sender_ip == ip);
        nic.pop_control();
        auto listener = tcp.open();
        CHECK(
            f.udp.local_address(IpAddress{ip}) && listener && tcp.bind(listener.value(), {ip, 5000})
            && tcp.listen(listener.value(), 1)
        );
        auto h = f.udp.open();
        CHECK(h && f.udp.bind(h.value(), IpAddress{ip}, 5000));
        auto incoming = frame4(self_mac, peer, ip, 9000, 5000);
        auto received = nic.receive(incoming, 1100);
        CHECK(received.family == net::Delivery::ipv4 && f.udp.deliver(received.packet));
        CHECK(f.udp.peek(h.value()));
        using Control = abi::linux_user::UdpControl<abi::linux_user::Profile::x86_64>;
        Control info{};
        info.packet(128, {.packet_info = true}, &nic, IpAddress{ip}, 64);
        CHECK(std::equal(ip.begin(), ip.end(), info.bytes.begin() + Control::header + 4));
        auto built = f.udp.build_datagram(h.value(), IpAddress{peer}, 9000, payload, frame);
        CHECK(built && built.value() && sent(frame).source == ip);
    }
    auto wildcard = f.udp.open();
    CHECK(wildcard && f.udp.build_datagram(wildcard.value(), IpAddress{remote}, 9000, payload, frame));
    CHECK(sent(frame).source == other);
    CHECK(nic.set_up(false) && nic.set_up(true) && nic.routes4().size() == 2);
    CHECK(nic.tick(3000) && nic.local(lease) && nic.source(server).value() == alias);
    // Both sources are waiting on the same unresolved neighbour.
    const wire::Ipv4 pending{192, 0, 2, 101};
    for (auto ip : {lease, alias})
    {
        auto built = wire::build_udp(std::span{frame}.subspan(14), ip, pending, 5000, 9000, 1, 64, payload);
        CHECK(built && nic.output(frame, built.value()).value() == 0);
    }
    CHECK(nic.arp().pending() == 2);
    CHECK(nic.tick(5000) && !nic.local(lease) && nic.local(alias) && !nic.addresses4()[0].secondary);
    CHECK(nic.arp().pending() == 1);
    CHECK(nic.change_neighbour(pending, server_mac, net::NeighbourState::permanent, false, true, true));
    CHECK(nic.flush([&](wire::Bytes packet) { return sent(packet).source == alias; }) == 1);
    CHECK(nic.routable(server) && nic.remove_ipv4(alias, 24) && !nic.routable(server) && nic.routable(gateway));
    for (u8 i = 6; i < 10; ++i)
    {
        CHECK(nic.add_ipv4({198, 51, 100, i}, 24));
    }
    CHECK(!nic.add_ipv4(lease, 24) && nic.routes4().size() == 1 && nic.local(other));
}

// Exercise the same prepare / output / completion boundary as Ethernet TCP.
void address_return()
{
    net::EthernetInterface nic;
    const wire::Ipv4 alias{192, 0, 2, 51};
    CHECK(nic.configure({self_mac, 1500, net::Ipv4Configuration{lease, 24, server, server_mac}, false}));
    CHECK(nic.add_ipv4(alias, 24, {}, "eth0:1"));
    net::tcp::Connection<> c;
    CHECK(c.active_open({alias, 5000}, {server, 9000}, 100, 0));
    std::array<std::byte, 1514> frame{};
    auto send = [&](u64 now, bool accepted)
    {
        auto packet = c.prepare(std::span{frame}.subspan(14), now);
        CHECK(packet && packet.value());
        auto framed = nic.output(frame, packet.value()->length, true);
        CHECK(bool(framed) == accepted);
        CHECK(c.complete_transmit(packet.value()->token, accepted, now, !accepted));
        auto ip = wire::ipv4(std::span{frame}.subspan(14));
        CHECK(ip && ip.value().source == alias);
        return wire::tcp(ip.value()).value().fields.sequence;
    };
    CHECK(send(0, true) == 100);
    auto synack = wire::build_tcp(
        frame,
        server,
        alias,
        1,
        64,
        {9000, 5000, 200, 101, wire::tcp_syn | wire::tcp_ack, 4000},
        {},
        {}
    );
    CHECK(synack && c.receive(std::span{frame}.first(synack.value()), 1));
    CHECK(send(1, true) == 101 && c.write(payload));
    CHECK(nic.remove_ipv4(alias, 24) && send(2, false) == 101);
    CHECK(!c.snapshot().flight && !c.snapshot().retransmissions);
    CHECK(nic.add_ipv4(alias, 24) && send(3, true) == 101);
    nic.set_carrier(false, 4);
    CHECK(!nic.running() && nic.local(alias) && c.tick(2000) && !c.snapshot().retransmissions);
    nic.set_carrier(true, 2001);
    CHECK(nic.running() && send(2001, true) == 101 && c.snapshot().retransmissions == 1);
}

// The boot configuration (static images) and runtime changes agree.
void static_configuration()
{
    net::EthernetInterface nic;
    net::NativeUdpService udp;
    CHECK(udp.attach_interface(nic));
    CHECK(udp.configure(net::NativeUdpLink{self_mac, server_mac, {192, 0, 2, 2}, server}));
    CHECK(
        nic.ipv4_address() == wire::Ipv4{192, 0, 2, 2} && nic.config().ipv4->gateway == server
        && nic.routes4().size() == 2
    );
    // The default route of the boot configuration is a configured route like any other.
    CHECK(nic.add_route4({}, 0, server, 100).code() == StatusCode::already_exists);
    // Autobind keeps the wildcard address in interface mode.
    auto socket = udp.open();
    CHECK(socket);
    std::array<std::byte, net::NativeUdpService::frame_capacity> out{};
    auto built = udp.build_datagram(socket.value(), IpAddress{server}, 9, payload, out);
    CHECK(built);
    auto binding = udp.binding(socket.value()).value();
    CHECK(binding.bound && binding.port >= 49152 && binding.address.unspecified());
    CHECK(sent({out.data(), built.value()}).source == wire::Ipv4{192, 0, 2, 2});
    // Replacing the address moves the wildcard socket's source with it.
    CHECK(nic.set_ipv4(lease, 24) && nic.add_route4({}, 0, server, 0));
    built = udp.build_datagram(socket.value(), IpAddress{server}, 9, payload, out);
    CHECK(built);
    CHECK(sent({out.data(), built.value()}).source == lease);
    // The static peer profile (no interface) keeps the exact local address.
    net::NativeUdpService standalone;
    CHECK(standalone.configure(net::NativeUdpLink{self_mac, server_mac, {192, 0, 2, 2}, server}));
    CHECK(standalone.route(IpAddress{limited}) == net::NativeUdpRoute::unreachable);
    auto plain = standalone.open();
    CHECK(plain && standalone.bind(plain.value(), IpAddress{}, 67));
}
} // namespace

int main()
{
    dhcp_transport();
    runtime_configuration();
    static_configuration();
    multi_address();
    address_return();
    std::printf("PASS net interface configuration scope=model checks=%zu\n", checks);
}

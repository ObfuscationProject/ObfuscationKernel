// Constructed packets and target records. No device or syscall execution.
#include <ok/abi/linux_udp_control.hpp>
#include <ok/user/linux_route_dump.hpp>
#include "tcp_test_storage.hpp"

#include <cstdio>
#include <cstdlib>

namespace
{
using namespace ok;
using namespace ok::net;
namespace lu = abi::linux_user;
usize checks;
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "NET6_FAIL line %d %s\n", __LINE__, #__VA_ARGS__);                                    \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr wire::Mac self{2, 1, 2, 3, 4, 5}, other{2, 6, 7, 8, 9, 10};
constexpr wire::Ipv4 local{192, 0, 2, 2}, remote{192, 0, 2, 1}, group{224, 0, 0, 251};
constexpr wire::Ipv6 group6{255, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 251};
const wire::Ipv6 router = wire::link_local_from_mac(other);
constexpr wire::Ipv6 dns{0x20, 1, 0xd, 0xb8, 0, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 53};
using Frame = std::array<std::byte, 1514>;

struct Link
{
    EthernetInterface nic;
    NativeUdpService udp;

    Link()
    {
        CHECK(udp.attach_interface(nic));
        CHECK(udp.configure(NativeUdpLink{self, other, local, remote}));
        CHECK(nic.tick(0));
        nic.pop_control();
        CHECK(nic.tick(1000));
        drain();
    }

    void drain()
    {
        while (nic.control())
        {
            nic.pop_control();
        }
    }
};

Frame advertisement(u32 valid, u32 preferred, u32 lifetime, bool malformed = false)
{
    Frame frame{};
    std::array<std::byte, 184> body{};
    body[8] = std::byte{1};
    body[9] = std::byte{1};
    for (usize i = 0; i < 6; ++i)
    {
        body[10 + i] = std::byte{other[i]};
    }
    for (usize n = 0; n < 4; ++n)
    {
        const usize at = 16 + n * 32;
        wire::be16(body, at, 0x0304);
        wire::be16(body, at + 2, 0x40c0);
        wire::tcp_detail::be32(body, at + 4, valid);
        wire::tcp_detail::be32(body, at + 8, preferred);
        wire::tcp_detail::be32(body, at + 16, 0x20010db8);
        body[at + 21] = std::byte(n + 1);
    }
    wire::be16(body, 144, 0x1802);
    wire::be16(body, 146, 0x4008);
    wire::tcp_detail::be32(body, 148, lifetime);
    for (usize i = 0; i < 8; ++i)
    {
        body[152 + i] = std::byte{dns[i]};
    }
    wire::be16(body, 160, malformed ? 0x1902 : 0x1903);
    wire::tcp_detail::be32(body, 164, lifetime);
    for (usize i = 0; i < 16; ++i)
    {
        body[168 + i] = std::byte{dns[i]};
    }
    const auto n = wire::build_icmp<
        wire::Ipv6Family>(std::span{frame}.subspan(14), router, wire::all_nodes, 255, 0, 134, 0, 1800, body);
    CHECK(n && wire::build_ethernet(frame, wire::multicast_mac(wire::all_nodes), other, 0x86dd, n.value()));
    return frame;
}

template <lu::Profile P>
void dumps(const EthernetInterface& nic)
{
    using L = lu::InterfaceIoctlLayout<P>;
    user::linux_bootstrap::RouteReply<P> answer{};
    answer.encode({.sequence = 8, .type = 68}, nic);
    CHECK(L::load16(answer.bytes, 4) == 68 && L::load(answer.bytes, 20, 4) == 1 && L::load16(answer.bytes, 18) == 24);
    CHECK(
        answer.bytes[32] == 25 && answer.bytes[39] == 60 && answer.bytes[55] == 53 && L::load16(answer.bytes, 58) == 1
    );
    user::linux_bootstrap::RouteReply<P> routes{};
    routes.encode({.sequence = 9, .type = 26}, nic);
    CHECK(L::load16(routes.bytes, 4) == 24 && routes.bytes[16] == 10 && L::load16(routes.bytes, routes.size - 16) == 3);
}

template <lu::Profile P>
void link_flags()
{
    using L = lu::InterfaceIoctlLayout<P>;
    EthernetInterface nic;
    CHECK(nic.configure({self, 1500, {}, true, {}}));
    const auto flags = [&]
    {
        user::linux_bootstrap::RouteReply<P> links{};
        links.encode({.sequence = 1, .type = 18}, nic);
        CHECK(L::load16(links.bytes, 4) == 16 && L::load(links.bytes, 20, 4) == 1);
        return L::load(links.bytes, 24, 4);
    };
    CHECK(flags() == 0x11043);
    nic.set_carrier(false, 0);
    CHECK(flags() == 0x1003);
    nic.set_carrier(true, 0);
    CHECK(nic.set_up(false) && flags() == 0x1002);
}

void autoconfiguration()
{
    EthernetInterface nic;
    CHECK(nic.configure({self, 1500, {}, true, []() -> std::optional<u64> { return 0x123456789ULL; }}));
    CHECK(nic.tick(0));
    nic.pop_control();
    CHECK(nic.tick(1000));
    nic.pop_control();
    CHECK(nic.receive(advertisement(9000, 10, 60, true), 1100).family == Delivery::none && nic.routes6().size() == 1);
    CHECK(nic.receive(advertisement(9000, 10, 60), 1200).family == Delivery::control);
    CHECK(nic.neighbours().find(router)->router);
    const auto route = nic.routes6().lookup(dns, 1200);
    CHECK(route && route.value().length == 64 && route.value().metric == 512);
    dumps<lu::Profile::mips>(nic);
    dumps<lu::Profile::x86_64>(nic);
    link_flags<lu::Profile::mips>();
    link_flags<lu::Profile::x86_64>();
    CHECK(nic.tick(1200) && nic.control_pending() == 4);
    while (nic.control())
    {
        nic.pop_control();
    }
    CHECK(nic.tick(1201) && nic.control_pending() == 4);
    while (nic.control())
    {
        nic.pop_control();
    }
    CHECK(nic.tick(2201));
    auto addresses = [&](Ipv6AddressState state)
    {
        usize n = 0;
        nic.each_ipv6(
            [&](const auto& a)
            {
                if (!wire::link_local(a.address) && a.state == state)
                {
                    ++n;
                }
            }
        );
        return n;
    };
    CHECK(addresses(Ipv6AddressState::preferred) == 8);
    CHECK(nic.source(dns).value()[15] == 0x89);
    CHECK(nic.tick(11200) && addresses(Ipv6AddressState::deprecated) == 8);
    nic.receive(advertisement(9000, 50, 0), 11201);
    CHECK(addresses(Ipv6AddressState::preferred) == 8);
    CHECK(nic.routes6().lookup(dns, 11201).value().length == 0);
    usize servers = 0;
    nic.each_server([&](auto) { ++servers; });
    CHECK(!servers);
    nic.receive(advertisement(0, 0, 1), 11202);
    CHECK(addresses(Ipv6AddressState::deprecated) == 8);
    CHECK(nic.tick(12203));
    nic.each_server([&](auto) { ++servers; });
    CHECK(!servers && nic.tick(7211202) && !addresses(Ipv6AddressState::deprecated));
}

void switches()
{
    EthernetInterface nic;
    const auto set = [&](std::string_view key, i32 value) { return nic.ipv6_setting(key, value, true); };
    CHECK(!set("disable_ipv6", 0));
    CHECK(nic.configure({self, 1500, {}, false}));
    CHECK(nic.ipv6_setting("disable_ipv6", {}, false).value() == 1);
    CHECK(!nic.ipv6_setting("disable_ipv6", 0, false));
    CHECK(nic.add_ipv6(dns, 64).code() == StatusCode::not_initialized);
    CHECK(set("disable_ipv6", 0) && nic.tick(0));
    nic.pop_control();
    CHECK(nic.tick(1000) && nic.control_pending() == 1);
    CHECK(set("accept_ra", 0) && !nic.control_pending());
    nic.receive(advertisement(100, 20, 60), 1001);
    CHECK(nic.routes6().size() == 1 && !nic.neighbours().find(router));
    CHECK(set("accept_ra", 2) && nic.tick(1002) && nic.control_pending() == 1);
    nic.pop_control();
    nic.receive(advertisement(100, 20, 60), 1003);
    CHECK(nic.routes6().size() > 1);
    CHECK(set("use_tempaddr", 2).status().code() == StatusCode::unsupported);
    u64 entropy = 0x123456789;
    CHECK(nic.ipv6_setting(
        "use_tempaddr",
        1,
        true,
        [](void* p) -> std::optional<u64> { return *static_cast<u64*>(p); },
        &entropy
    ));
    auto drain = [&]()
    {
        while (nic.control())
        {
            nic.pop_control();
        }
    };
    CHECK(nic.tick(1003));
    drain();
    CHECK(nic.tick(1004));
    drain();
    CHECK(nic.tick(2004) && nic.source(dns).value().back() != 0x89);
    CHECK(set("use_tempaddr", 2) && nic.source(dns).value().back() == 0x89);
    CHECK(set("use_tempaddr", 0) && nic.source(dns).value().back() != 0x89);
    nic.each_ipv6([](const auto& a) { CHECK(!a.temporary); });
    CHECK(nic.add_ipv6(dns, 64) && nic.add_route6({}, 0, router, 50));
    CHECK(nic.tick(2005) && nic.control_pending() == 1);
    CHECK(set("disable_ipv6", 1) && !nic.control_pending());
    CHECK(!nic.source(dns) && !nic.routable(router) && !nic.local(dns));
    CHECK(nic.tick(5000) && !nic.control_pending());
    CHECK(set("disable_ipv6", 0) && nic.tick(5001) && nic.control_pending() == 2);
    drain();
    CHECK(nic.tick(6001) && nic.local(dns));
    CHECK(nic.routes6().lookup({}, 6001).value().metric == 50);
    EthernetInterface small;
    CHECK(small.configure({self, 1200, {}, false}) && !small.ipv6_setting("disable_ipv6", 0, true));
}

void manual()
{
    Link link;
    auto& nic = link.nic;
    auto second = dns;
    ++second[15];
    CHECK(nic.add_ipv6(dns, 64, {.valid = 4, .preferred = 2}));
    CHECK(nic.add_ipv6(second, 64));
    CHECK(nic.tick(1001) && nic.control_pending() == 2 && !nic.local(dns));
    CHECK(nic.remove_ipv6(second, 64) && nic.control_pending() == 1);
    CHECK(nic.routes6().lookup(second, 1001) && !nic.routes6().lookup(second, 5000));
    link.drain();
    CHECK(nic.tick(2001, false) && nic.dad_needs_rx() && !nic.local(dns));
    nic.finish_receive();
    CHECK(nic.local(dns) && nic.source(second).value() == dns);
    const auto socket = link.udp.open(Family::ipv6).value();
    CHECK(link.udp.bind(socket, dns, 9000) && link.udp.connect(socket, second, 53));
    CHECK(nic.tick(3000));
    bool deprecated = false;
    nic.each_ipv6([&](const auto& a) { deprecated |= a.address == dns && a.state == Ipv6AddressState::deprecated; });
    CHECK(deprecated && nic.local(dns));
    CHECK(nic.tick(5000) && !nic.local(dns) && !nic.routes6().lookup(second, 5000));
    Frame out{};
    CHECK(link.udp.binding(socket) && !link.udp.build_datagram(socket, second, 53, {}, out));
    CHECK(nic.add_ipv6(dns, 128) && nic.routes6().size() == 1 && nic.tick(5100));
    CHECK(nic.set_up(false) && nic.set_up(true) && nic.tick(6200) && !nic.local(dns));
    CHECK(nic.control_pending() == 1);
    Frame frame{};
    const auto group = wire::solicited_node(dns);
    auto n = wire::build_neighbor_solicitation(std::span{frame}.subspan(14), {}, group, dns, {});
    CHECK(n && wire::build_ethernet(frame, wire::multicast_mac(group), other, 0x86dd, n.value()));
    CHECK(nic.receive(frame, 6201).family == Delivery::control && !nic.control_pending());
    CHECK(nic.tick(8000) && !nic.local(dns));
    user::linux_bootstrap::RouteReply<lu::Profile::mips> reply;
    reply.encode({.type = 22, .family = 10}, nic);
    CHECK(reply.bytes[64 + 18] == (128 | 64 | 8));
    CHECK(nic.remove_ipv6(dns, 128) && nic.add_ipv6(dns, 128));
    CHECK(nic.tick(8001));
    link.drain();
    CHECK(nic.tick(9001) && nic.local(dns) && nic.routes6().size() == 1);
    CHECK(nic.remove_ipv6(dns, 128));

    auto prefix = dns;
    prefix[5] = 1;
    const auto stable = wire::with_interface_id(mask_prefix(prefix, 64), self);
    CHECK(nic.add_ipv6(stable, 64, {.nodad = true}));
    CHECK(nic.receive(advertisement(10, 1, 1), 9100).family == Delivery::control);
    CHECK(nic.add_route6({}, 0, router, 100));
    auto manual_router = router;
    ++manual_router.back();
    CHECK(nic.add_route6({}, 0, manual_router, 50));
    CHECK(nic.routes6().lookup({}, 9100).value().next_hop == manual_router);
    CHECK(nic.remove_route6({}, 0, manual_router, 50));
    CHECK(nic.routes6().lookup({}, 9100).value().metric == 100);
    CHECK(nic.receive(advertisement(0, 0, 0), 9200).family == Delivery::control);
    CHECK(nic.set_up(false) && nic.tick(2000000) && nic.set_up(true));
    CHECK(nic.routes6().lookup({}, nic.now()).value().metric == 100);
    CHECK(nic.local(stable) && !nic.routes6().lookup(prefix, nic.now()).value().gateway);
    nic.each_ipv6(
        [&](const auto& a)
        {
            if (a.address == stable)
            {
                CHECK(a.valid_until == ~u64{0} && a.preferred_until == ~u64{0});
            }
        }
    );
    CHECK(nic.remove_ipv6(stable, 64) && nic.routes6().lookup(prefix, nic.now()).value().gateway);
}

void manual_limits()
{
    EthernetInterface nic;
    CHECK(nic.configure({self}));
    auto ip = dns;
    for (usize i = 1; i < 16; ++i)
    {
        ip[7] = i;
        CHECK(nic.add_route6(ip, 64, {}, 1));
    }
    CHECK(nic.add_ipv6(dns, 64).code() == StatusCode::no_memory && nic.routes6().size() == 16);
    CHECK(nic.add_route6({}, 0, router, 1).code() == StatusCode::no_memory);
    CHECK(nic.remove_route6(ip, 64, {}, 1));
    for (usize i = 1; i < 13; ++i)
    {
        ip.back() = i;
        CHECK(nic.add_ipv6(ip, 128));
    }
    CHECK(nic.add_ipv6(dns, 64).code() == StatusCode::no_memory && nic.routes6().size() == 15);
    CHECK(nic.remove_ipv6(ip, 128) && nic.add_ipv6(dns, 64));
    CHECK(nic.routes6().size() == 16);
}

void fragments()
{
    Link sender;
    EthernetInterface receiver;
    CHECK(receiver.configure({other, 1500, Ipv4Configuration{remote, 24}, false}));
    auto& udp = sender.udp;
    const u32 h = udp.open().value();
    CHECK(udp.connect(h, remote, 53));
    const auto port = udp.binding(h).value().port;
    auto opt = udp.options(h).value();
    opt.discover = 2;
    CHECK(udp.set_options(h, opt));
    Frame out{};
    std::array<std::byte, 1400> data{};
    data.back() = std::byte{7};
    CHECK(udp.build_datagram(h, remote, 53, data, out));
    CHECK(!udp.icmp_error(local, port, remote, 54, {wire::IcmpErrorKind::mtu, false, 576}).value());
    CHECK(udp.icmp_error(local, port, remote, 53, {wire::IcmpErrorKind::mtu, false, 576}).value());
    CHECK(udp.path_mtu(h).value() == 576);
    CHECK(udp.build_datagram(h, remote, 53, data, out).status().code() == StatusCode::message_size);
    opt.discover = 1;
    CHECK(udp.set_options(h, opt));
    CHECK(udp.build_datagram(h, remote, 53, data, out).value() == 0);
    std::array<Frame, 3> frames{};
    for (auto& f : frames)
    {
        auto part = sender.nic.control();
        CHECK(part && part->size() <= 590);
        bulk::copy(f.data(), part->data(), part->size());
        sender.nic.pop_control();
    }
    CHECK(receiver.receive(frames[2], 0).family == Delivery::control);
    CHECK(receiver.receive(frames[1], 1).family == Delivery::control);
    auto whole = receiver.receive(frames[0], 2);
    CHECK(whole.family == Delivery::ipv4 && whole.packet.size() == 1428);
    auto parsed = wire::udp(whole.v4);
    CHECK(parsed && parsed.value().payload.back() == std::byte{7});
    CHECK(receiver.receive(frames[0], 3).family == Delivery::control);
    CHECK(receiver.receive(frames[0], 4).family == Delivery::none);
    CHECK(receiver.receive(frames[1], 5).family == Delivery::control);
    CHECK(receiver.receive(frames[2], 6).family == Delivery::control);
    CHECK(receiver.receive(frames[0], 30005).family == Delivery::control);
    auto ip = std::span{frames[1]}.subspan(14, 20);
    wire::be16(ip, 6, 0x3fff);
    wire::be16(ip, 10, 0);
    wire::be16(ip, 10, wire::checksum(ip));
    CHECK(receiver.receive(frames[1], 30006).family == Delivery::none);
    CHECK(sender.nic.tick(601000) && udp.path_mtu(h).value() == 1500);
    opt.discover = 0;
    CHECK(udp.set_options(h, opt) && udp.build_datagram(h, remote, 53, data, out));
    CHECK(!wire::ipv4(std::span{out}.subspan(14)).value().dont_fragment);
    sender.drain();
    NativeUdpService sink;
    CHECK(sink.attach_interface(receiver) && sink.configure(receiver.config()));
    auto server = sink.open().value();
    CHECK(sink.bind(server, {}, 53));
    std::array<std::byte, 4096> large{};
    large.back() = std::byte{9};
    CHECK(udp.build_datagram(h, remote, 53, large, out).value() == 0 && sender.nic.control_pending() == 3);
    for (usize n = 0; n < 3; ++n)
    {
        auto received = receiver.receive(*sender.nic.control(), 30007);
        if (n == 2)
        {
            CHECK(received.family == Delivery::ipv4);
            for (usize i = 0; i < 3; ++i)
            {
                CHECK(
                    sink.deliver(received.packet).value().kind
                    == (i == 2 ? NativeUdpFrameKind::dropped : NativeUdpFrameKind::udp_queued)
                );
            }
        }
        sender.nic.pop_control();
    }
    NativeUdpService::Transfer::Buffer scratch{};
    NativeUdpService::Transfer transfer{sink, scratch};
    auto got = transfer.receive(server, false);
    CHECK(got && got.value().payload.size() == 4096 && got.value().payload.back() == std::byte{9});
}

void leases()
{
    EthernetInterface nic;
    using S = EthernetInterface::LeaseState;
    CHECK(nic.configure({self, 1500, {}, false}));
    CHECK(nic.probe_lease(local) == S::probing);
    CHECK(nic.tick(0) && nic.tick(9000) && nic.control_pending() == 1);
    const auto arp = wire::arp(nic.control()->subspan(14));
    CHECK(arp && wire::unspecified(arp.value().sender_ip) && arp.value().target_ip == local);
    nic.pop_control();
    Frame claim{};
    CHECK(wire::build_arp(std::span{claim}.subspan(14), 1, other, {}, {}, local));
    CHECK(wire::build_ethernet(claim, wire::broadcast_mac, other, 0x806, 28));
    nic.receive(claim, 9001);
    CHECK(nic.probe_lease(local) == S::conflict && !nic.ipv4_address());
    CHECK(nic.probe_lease(remote) == S::probing);
    for (u64 t : {9100, 10100, 11100})
    {
        CHECK(nic.tick(t) && nic.control());
        nic.pop_control();
    }
    CHECK(nic.tick(13100, false) && nic.probe_lease(remote) == S::probing && nic.dad_needs_rx());
    nic.finish_receive();
    CHECK(nic.probe_lease(remote) == S::available);
}

void mapped()
{
    Link f;
    auto& udp = f.udp;
    const auto h = udp.open(Family::ipv6).value(), client = udp.open().value();
    CHECK(udp.set_options(h, {.v6_only = false}));
    CHECK(udp.bind(h, wire::Ipv6{}, 5353));
    CHECK(!udp.bind(client, local, 5353));
    CHECK(!udp.set_options(h, {}));
    const IpAddress loop{127, 0, 0, 1};
    Frame out{};
    CHECK(udp.build_datagram(client, loop, 5353, {}, out));
    auto d = udp.peek(h);
    CHECK(d && d.value().source == loop.named(Family::ipv6));
    CHECK(udp.build_datagram(h, d.value().source, d.value().source_port, {}, out));
    CHECK(udp.peek(client).value().source == loop);
    NativeTcpStreamService tcp{{42}};
    HostedTcpStorage storage(tcp);
    const auto server = tcp.open(Family::ipv6).value(), sender = tcp.open(Family::ipv6).value();
    CHECK(tcp.set_options(server, {.v6_only = false}) && tcp.set_options(sender, {.v6_only = false}));
    CHECK(tcp.bind(server, {wire::Ipv6{}, 5353}, false, true) && tcp.listen(server, 2));
    CHECK(!tcp.bind(sender, {loop, 5353}));
    CHECK(tcp.bind(sender, {loop.named(Family::ipv6), 50000}));
    CHECK(tcp.set_options(sender, {.v6_only = false, .bound_device = true}));
    CHECK(!tcp.connect(sender, {loop.named(Family::ipv6), 5353}, 123, 1));
    CHECK(tcp.set_options(sender, {.v6_only = false, .bound_device = true, .loop_device = true}));
    CHECK(tcp.connect(sender, {loop.named(Family::ipv6), 5353}, 123, 1));
    auto iss = [](tcp::Endpoint, tcp::Endpoint) -> Result<u32> { return 456; };
    CHECK(tcp.endpoints().loopback(1, iss));
    auto accepted = tcp.accept(server);
    CHECK(accepted && tcp.snapshot(accepted.value()).value().family == Family::ipv6);
}

void multicast()
{
    Link f;
    auto& udp = f.udp;
    const auto a = udp.open().value(), b = udp.open().value(), c = udp.open().value();
    for (auto h : {a, b, c})
    {
        CHECK(udp.set_options(h, {.reuse_address = true, .reuse_port = h != a, .multicast_ttl = 255}));
        CHECK(udp.bind(h, h == c ? IpAddress{group} : IpAddress{}, 5353));
    }
    CHECK(udp.membership(a, Membership::join, group));
    CHECK(udp.membership(b, Membership::join, group, remote));
    CHECK(udp.membership(c, Membership::join, group));
    CHECK(!udp.membership(a, Membership::join, group));
    CHECK(f.nic.tick(1001));
    auto report = wire::ipv4(f.nic.control()->subspan(14));
    CHECK(report && report.value().protocol == 2 && report.value().ttl == 1);
    CHECK(wire::checksum(report.value().payload) == 0 && wire::byte(report.value().payload, 8) == 4);
    f.drain();
    Frame frame{};
    CHECK(udp.build_datagram(a, group, 5353, {}, frame));
    CHECK(wire::byte(frame, 22) == 255 && wire::byte(frame, 0) == 1);
    CHECK(udp.peek(a) && udp.peek(c) && !udp.peek(b));
    CHECK(udp.consume(a) && udp.consume(c));
    auto opts = udp.options(a).value();
    opts.multicast_loop = false;
    CHECK(udp.set_options(a, opts) && udp.build_datagram(a, group, 5353, {}, frame));
    CHECK(!udp.peek(a) && !udp.peek(c));
    auto n = wire::build_udp(std::span{frame}.subspan(14), remote, group, 5353, 5353, 1, 255, {});
    CHECK(n && wire::build_ethernet(frame, {1, 0, 94, 0, 0, 251}, other, 0x800, n.value()));
    auto received = f.nic.receive(frame, 1002);
    CHECK(received.family == Delivery::ipv4 && received.multicast);
    CHECK(udp.deliver(received.packet));
    CHECK(udp.peek(a) && udp.peek(b) && udp.peek(c));
    CHECK(udp.membership(a, Membership::block, group, remote) && udp.consume(a));
    CHECK(udp.deliver(received.packet) && !udp.peek(a));
    CHECK(udp.close(a) && udp.close(b) && udp.close(c));
    CHECK(f.nic.receive(frame, 1003).family == Delivery::none);
    const auto h = udp.open(Family::ipv6).value();
    CHECK(udp.membership(h, Membership::join, group6, router));
    CHECK(f.nic.tick(1004));
    bool mld = false;
    while (f.nic.control())
    {
        if (wire::be16(*f.nic.control(), 12) == 0x86dd)
        {
            auto ip = wire::ipv6(f.nic.control()->subspan(14));
            CHECK(ip && ip.value().hop_limit == 1);
            const auto message = wire::icmp<wire::Ipv6Family>(ip.value());
            CHECK(message && message.value().type == 143 && wire::be16(message.value().message, 10) == 1);
            mld = true;
        }
        f.nic.pop_control();
    }
    CHECK(mld);
    std::array<std::byte, 28> query{};
    query[0] = std::byte{130};
    wire::be16(query, 26, 1);
    CHECK(!f.nic.multicast().query(query, true, wire::all_nodes, 1005));
    wire::be16(query, 26, 0);
    CHECK(f.nic.multicast().query(query, true, wire::all_nodes, 1005));
    CHECK(f.nic.tick(1005) && f.nic.control());
    for (u8 i = 1; i < 16; ++i)
    {
        CHECK(udp.membership(h, Membership::join, wire::Ipv6{255, 5, i}));
    }
    CHECK(udp.membership(h, Membership::join, wire::Ipv6{255, 5, 16}).code() == StatusCode::no_space);
}

template <lu::Profile P>
void options()
{
    using Ip = lu::UdpIpOptions<P>;
    using L = typename Ip::L;
    using Control = lu::UdpControl<P>;
    Link f;
    auto& udp = f.udp;
    const auto v6 = udp.open(Family::ipv6).value(), v4 = udp.open().value();
    auto set = [&](u32 h, u32 option, std::span<const u8> data)
    { return Ip::set(udp, h, udp.options(h).value(), h == v6, option, data); };
    std::array<u8, 4> word{};
    L::store(word, 0, 4, 1);
    CHECK(!set(v6, 49, word) && !set(v6, 51, word) && !set(v6, 25, word));
    CHECK(!set(v4, 8, word) && !set(v4, 12, word));
    std::array<u8, 12> request{224, 0, 0, 251, 192, 0, 2, 2, 192, 0, 2, 1};
    CHECK(!set(v4, 39, request));
    CHECK(set(v4, 39, request) == *lu::UdpConstants<P>::errno_number(lu::UdpErrno::e_addrinuse));
    CHECK(!set(v4, 40, request));
    CHECK(set(v4, 39, std::span{request}.first(11)) == 22);
    std::array<u8, L::word + 256> source{};
    L::store(source, 0, 4, 1);
    L::store16(source, L::word, 10);
    L::store16(source, L::word + 128, 10);
    for (usize i = 0; i < 16; ++i)
    {
        source[L::word + 8 + i] = group6[i];
        source[L::word + 136 + i] = router[i];
    }
    CHECK(!set(v6, 46, source));
    CHECK(!set(v6, 47, source));
    L::store(source, 0, 4, 3);
    CHECK(set(v6, 46, source) == 19);
    CHECK(!set(v4, 33, std::array<u8, 1>{255}));
    usize size = 1;
    CHECK(!Ip::get(udp, v4, udp.options(v4).value(), false, 33, word, size) && word[0] == 255);
    L::store(word, 0, 4, 6);
    CHECK(set(v4, 10, word) == 22);
    for (bool ipv6 : {false, true})
    {
        const auto dest = ipv6 ? IpAddress{wire::link_local_from_mac(self)} : IpAddress{local};
        const auto opt = udp.options(ipv6 ? v6 : v4).value();
        Control record{};
        record.packet(128, opt, &f.nic, dest, 255);
        const auto second = Control::aligned(Control::header + (ipv6 ? 20 : 12));
        CHECK(!record.truncated && record.used == second + Control::aligned(Control::header + 4));
        CHECK(L::load(record.bytes, second + Control::header, 4) == 255);
        IpAddress from{};
        int hops = -1;
        auto input = std::span{record.bytes}.first(record.used);
        CHECK(!Control::parse(input, dest, udp, from, hops) && from == dest && hops == 255);
        input[0] = 255;
        CHECK(Control::parse(input, dest, udp, from, hops) == 22);
        Control small{};
        small.packet(Control::header + 1, opt, &f.nic, dest, 255);
        CHECK(small.truncated && small.used == Control::header + 1);
    }
    {
        // A dual-stack server answers from the address its IPv6 record names.
        const auto mapped = IpAddress{local}.named(Family::ipv6), to = IpAddress{remote}.named(Family::ipv6);
        Control record{};
        record.packet(128, {.packet_info6 = true}, &f.nic, local, 64);
        const auto input = std::span{record.bytes}.first(record.used);
        IpAddress from{};
        int hops = -1;
        CHECK(!Control::parse(input, to, udp, from, hops) && from == mapped.unmapped());
        CHECK(Control::parse(input, remote, udp, from, hops) == 22);
        record.bytes[Control::header + 12] ^= 1;
        CHECK(
            Control::parse(input, to, udp, from, hops)
            == *lu::UdpConstants<P>::errno_number(lu::UdpErrno::e_addrnotavail)
        );
        record.bytes[Control::header] ^= 1;
        CHECK(Control::parse(input, to, udp, from, hops) == 22);
    }
    CHECK(udp.connect(v6, router, 53));
    auto port = udp.binding(v6).value().port;
    CHECK(udp.icmp_error(
                 wire::link_local_from_mac(self),
                 port,
                 router,
                 53,
                 {wire::IcmpErrorKind::mtu, false, 1280},
                 router,
                 2,
                 0
    )
              .value());
    CHECK(udp.path_mtu(v6).value() == 1280 && udp.readiness(v6).value().queued_error);
    Frame out{};
    std::array<std::byte, 1300> payload{};
    CHECK(udp.build_datagram(v6, router, 53, payload, out).status().code() == StatusCode::message_size);
    Control error{};
    error.error(128, udp.pop_error(v6).value());
    CHECK(!udp.pop_error(v6) && !udp.readiness(v6).value().queued_error);
    CHECK(L::load(error.bytes, Control::header, 4) == *lu::UdpConstants<P>::errno_number(lu::UdpErrno::e_msgsize));
    CHECK(error.bytes[Control::header + 4] == 3 && L::load(error.bytes, Control::header + 8, 4) == 1280);
    CHECK(L::load16(error.bytes, Control::header + 16) == 10);
    auto opt = udp.options(v4).value();
    opt.bound_device = true;
    CHECK(udp.set_options(v4, opt));
    CHECK(!udp.build_datagram(v4, {127, 0, 0, 1}, 53, {}, out));
}
} // namespace

int main()
{
    autoconfiguration();
    manual();
    switches();
    manual_limits();
    fragments();
    leases();
    mapped();
    multicast();
    options<lu::Profile::i386>();
    options<lu::Profile::x86_64>();
    options<lu::Profile::aarch64>();
    options<lu::Profile::arm32>();
    options<lu::Profile::rv64>();
    options<lu::Profile::rv32>();
    options<lu::Profile::loongarch64>();
    options<lu::Profile::mips>();
    options<lu::Profile::mips64>();
    options<lu::Profile::ppc>();
    std::printf(
        "PASS net6 packet and ABI models checks=%zu interface=%zu udp=%zu\n",
        checks,
        sizeof(EthernetInterface),
        sizeof(NativeUdpService)
    );
}

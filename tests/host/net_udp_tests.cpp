#include <ok/net/native_udp.hpp>

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ok;
namespace wire = ok::net::wire;
using net::Family;
using net::IpAddress;

namespace
{
usize checks{};
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            std::fprintf(stderr, "NET_UDP_FAIL line=%d check=%zu: %s\n", __LINE__, checks, #condition);                \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

const wire::Mac self_mac{0x52, 0x54, 0, 0x12, 0x34, 0x56}, router_mac{0x52, 0x55, 0x0a, 0, 2, 2};
const wire::Ipv4 self4{10, 0, 2, 15}, router4{10, 0, 2, 2};
const wire::Ipv6 self6 = wire::link_local_from_mac(self_mac), router6 = wire::link_local_from_mac(router_mac);
const std::array<std::byte, 5> payload{std::byte{'h'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'}};

std::vector<std::byte> udp6(const wire::Ipv6& source, const wire::Ipv6& destination, u16 port)
{
    std::vector<std::byte> out(128);
    auto n = wire::build_udp<wire::Ipv6Family>(out, source, destination, 4000, port, 0, 64, payload);
    CHECK(n);
    out.resize(n.value());
    return out;
}

std::vector<std::byte> udp4(const wire::Ipv4& source, const wire::Ipv4& destination, u16 port)
{
    std::vector<std::byte> out(128);
    auto n = wire::build_udp(out, source, destination, 4000, port, 7, 64, payload);
    CHECK(n);
    out.resize(n.value());
    return out;
}

struct Fixture
{
    net::EthernetInterface nic{};
    net::NativeUdpService udp{};

    Fixture()
    {
        CHECK(udp.attach_interface(nic));
        CHECK(udp.configure({self_mac, router_mac, self4, router4}));
        CHECK(nic.configured() && nic.tick(0) && nic.control());
        nic.pop_control();
        CHECK(nic.tick(1000) && nic.local(self6));
        while (nic.control())
        {
            nic.pop_control();
        }
    }
};

void colliding_ports()
{
    Fixture f;
    auto& udp = f.udp;
    const auto first = udp.open().value(), second = udp.open().value();
    CHECK(udp.bind(first, self4, 7000) && udp.bind(second, self4, 7016));
    const auto arrive = [&](u16 port) { return udp.deliver(udp4(router4, self4, port)).value(); };
    CHECK(arrive(7000).queued_handle == first && arrive(7016).queued_handle == second);
    CHECK(udp.close(first));
    const auto replacement = udp.open().value();
    CHECK(first != replacement && udp.bind(replacement, self4, 7001));
    CHECK(arrive(7000).kind == net::NativeUdpFrameKind::unbound);
    CHECK(arrive(7016).queued_handle == second && arrive(7001).queued_handle == replacement);
}

void shared_binds()
{
    Fixture f;
    auto& udp = f.udp;
    auto open = [&](u32 uid, bool address, bool port)
    {
        auto s = udp.open(Family::ipv4, uid);
        CHECK(s && udp.set_options(s.value(), {.reuse_address = address, .reuse_port = port}));
        return s.value();
    };
    auto arrive = [&](u32 expected)
    {
        CHECK(udp.deliver(udp4(router4, self4, 9000)).value().queued_handle == expected);
        CHECK(udp.consume(expected));
    };
    const auto a = open(1, true, false), b = open(2, true, false), other = open(1, false, false);
    CHECK(udp.bind(a, {}, 9000));
    CHECK(udp.bind(other, self4, 9000).code() == StatusCode::already_exists);
    CHECK(udp.bind(b, self4, 9000));
    arrive(b);
    CHECK(udp.close(a));
    const auto wildcard = open(1, true, false);
    CHECK(udp.bind(wildcard, {}, 9000));
    arrive(b);
    CHECK(udp.close(wildcard));
    const auto latest = open(1, true, false);
    CHECK(udp.bind(latest, self4, 9000));
    arrive(latest);
    CHECK(udp.connect(b, router4, 4000));
    arrive(b);
    CHECK(udp.connect(b, router4, 4001));
    arrive(latest);
    CHECK(udp.close(latest) && udp.close(b));
    CHECK(udp.bind(other, {}, 9000));
    const auto first = open(3, true, true), second = open(3, false, true), foreign = open(4, true, true);
    CHECK(!udp.bind(first, self4, 9000) && udp.close(other));
    CHECK(udp.bind(first, self4, 9000));
    CHECK(udp.bind(foreign, {}, 9000).code() == StatusCode::already_exists);
    CHECK(udp.bind(second, self4, 9000));
    CHECK(!udp.set_options(first, {}));
    CHECK(udp.close(first));
    arrive(second);
}

void reuse_port()
{
    Fixture f;
    auto& udp = f.udp;
    auto receiver = [&](IpAddress local)
    {
        auto socket = udp.open();
        CHECK(socket && udp.set_options(socket.value(), {.reuse_port = true}));
        CHECK(udp.bind(socket.value(), local, 9000));
        return socket.value();
    };
    const auto wildcard = receiver({}), a = receiver(self4), b = receiver(self4);
    auto deliver = [&](wire::Ipv4 source, u16 port)
    {
        std::array<std::byte, 64> packet{};
        auto length = wire::build_udp(packet, source, self4, port, 9000, 7, 64, payload);
        CHECK(length);
        auto queued = udp.deliver(std::span{packet}.first(length.value()));
        CHECK(queued && (queued.value().queued_handle == a || queued.value().queued_handle == b));
        CHECK(udp.consume(queued.value().queued_handle));
        return queued.value().queued_handle;
    };
    const auto peer = deliver(router4, 4000);
    bool by_address{}, by_port{};
    for (u8 i = 1; i <= 16; ++i)
    {
        CHECK(deliver(router4, 4000) == peer);
        by_address |= deliver({192, 0, 2, i}, 4000) != peer;
        by_port |= deliver(router4, 4000 + i) != peer;
    }
    CHECK(by_address && by_port && !udp.peek(wildcard));
}

void bursts()
{
    Fixture f;
    auto& udp = f.udp;
    using Kind = net::NativeUdpFrameKind;
    auto open = [&](u32 uid, u16 port)
    {
        auto socket = udp.open(Family::ipv4, uid);
        CHECK(socket && udp.bind(socket.value(), {}, port));
        return socket.value();
    };
    const auto first = open(1, 9000);
    std::array<std::byte, 1472> body{};
    std::array<std::byte, 1500> packet{};
    usize delivered{};
    for (usize left = 65536; left;)
    {
        usize count{};
        while (count < udp.burst_capacity && left)
        {
            const usize n = left < body.size() ? left : body.size();
            body[0] = std::byte{static_cast<u8>(7 - count)};
            auto built = wire::build_udp(packet, router4, self4, 4000, 9000, 7, 64, std::span{body}.first(n));
            CHECK(built);
            CHECK(udp.deliver(std::span{packet}.first(built.value())).value().kind == Kind::udp_queued);
            ++count;
            left -= n;
        }
        for (usize i = 0; i < count; ++i)
        {
            auto d = udp.peek(first);
            CHECK(d && wire::byte(d.value().payload, 0) == 7 - i);
            delivered += d.value().payload.size();
            CHECK(udp.consume(first));
        }
    }
    CHECK(delivered == 65536 && udp.dropped_frames() == 0);
    std::printf("UDP burst bytes=%zu service_bytes=%zu\n", delivered, sizeof(udp));

    auto fill = [&](u16 port, usize count)
    {
        auto data = udp4(router4, self4, port);
        for (usize i = 0; i < count; ++i)
        {
            CHECK(udp.deliver(data).value().kind == Kind::udp_queued);
        }
        CHECK(udp.deliver(data).value().kind == Kind::dropped);
    };
#ifdef OK_SMALL_UDP_POOL
    CHECK(sizeof(udp) < 52 * 1024 && udp.datagrams == 32 && udp.burst_capacity == 2);
    fill(9000, 2);
    for (u16 i = 1; i < 16; ++i)
    {
        open(1, 9000 + i);
        fill(9000 + i, 2);
    }
    CHECK(udp.consume(first));
    fill(9000, 1);
#else
    fill(9000, 8);
    for (u16 i = 1; i < 16; ++i)
    {
        open(i / 3 + 1, 9000 + i);
        fill(9000 + i, i >= 6 ? 2 : (i % 3 == 2 ? 6 : 8));
    }
    CHECK(udp.consume(first));
    fill(9002, 1);
    udp.take_changed([](u32) {});
    CHECK(udp.close(first));
    auto replacement = open(4, 9000);
    CHECK(first != replacement && udp.changed_slot(first & 0xff));
    CHECK(udp.take_changed([&](u32 handle) { CHECK(handle == replacement); }) == 1);
    CHECK(!udp.take_changed([](u32) {}));
    fill(9002, 1);
    fill(9006, 4);
#endif
}

void ipv6_sockets()
{
    Fixture f;
    // A standalone service has no interface and refuses IPv6.
    net::NativeUdpService standalone;
    CHECK(standalone.open(Family::ipv6).status().code() == StatusCode::unsupported);
    auto socket = f.udp.open(Family::ipv6);
    CHECK(socket);
    CHECK(f.udp.family(socket.value()).value() == Family::ipv6);
    CHECK(!f.udp.bind(socket.value(), IpAddress{self4}, 5353));
    CHECK(f.udp.bind(socket.value(), IpAddress{wire::Ipv6{}}, 5353));
    auto binding = f.udp.binding(socket.value());
    CHECK(binding && binding.value().bound && binding.value().address.v6() && binding.value().address.unspecified());
    // Delivery by family and port; the IPv4 datagram to the same port is not for it.
    auto packet = udp6(router6, self6, 5353);
    auto queued = f.udp.deliver(packet);
    CHECK(queued && queued.value().kind == net::NativeUdpFrameKind::udp_queued);
    auto v4 = udp4(router4, self4, 5353);
    auto other = f.udp.deliver(v4);
    CHECK(other && other.value().kind == net::NativeUdpFrameKind::unbound);
    auto datagram = f.udp.peek(socket.value());
    CHECK(
        datagram && datagram.value().source == router6 && datagram.value().source_port == 4000
        && datagram.value().payload.size() == 5
    );
    CHECK(f.udp.consume(socket.value()));
    auto unbound = udp6(router6, self6, 9);
    auto refused = f.udp.deliver(unbound);
    CHECK(refused && refused.value().kind == net::NativeUdpFrameKind::unbound);
    // A zero IPv6 checksum is invalid and dropped.
    auto zero = udp6(router6, self6, 5353);
    zero[46] = zero[47] = std::byte{};
    auto dropped = f.udp.deliver(zero);
    CHECK(dropped && dropped.value().kind == net::NativeUdpFrameKind::dropped);

    // Send: the router is unknown, so the datagram is held and resolution starts.
    std::array<std::byte, net::NativeUdpService::frame_capacity> frame{};
    CHECK(!f.udp.build_datagram(socket.value(), IpAddress{router4}, 53, payload, frame));
    auto built = f.udp.build_datagram(socket.value(), IpAddress{router6}, 53, payload, frame);
    CHECK(built && built.value() == 0 && f.nic.neighbours().pending() == 1);
    CHECK(f.nic.tick(1100) && f.nic.control());
    while (f.nic.control())
    {
        f.nic.pop_control();
    }
    // The router answers; the held datagram leaves with its link address and our link-local source.
    std::array<std::byte, 128> advert{};
    auto na = wire::build_neighbor_advertisement(
        std::span{advert}.subspan(14),
        router6,
        self6,
        router6,
        true,
        true,
        true,
        router_mac
    );
    CHECK(na && wire::build_ethernet(advert, self_mac, router_mac, wire::ethertype_ipv6, na.value()));
    f.nic.receive({advert.data(), 14 + na.value()}, 1200);
    usize sent = 0;
    f.nic.flush(
        [&](wire::Bytes out)
        {
            auto eth = wire::ethernet(out);
            CHECK(eth && eth.value().destination == router_mac);
            auto ip = wire::ipv6(eth.value().payload);
            CHECK(ip && ip.value().source == self6 && ip.value().destination == router6);
            auto d = wire::udp<wire::Ipv6Family>(ip.value());
            CHECK(d && d.value().destination_port == 53 && d.value().source_port == 5353);
            ++sent;
            return true;
        }
    );
    CHECK(sent == 1);
    // Now resolved: a second datagram is framed at once.
    built = f.udp.build_datagram(socket.value(), IpAddress{router6}, 53, payload, frame);
    CHECK(built && built.value() == 14 + 40 + 8 + 5);
    // Connect fixes the peer; the source address is selected for it.
    auto connected = f.udp.open(Family::ipv6);
    CHECK(connected);
    CHECK(f.udp.connect(connected.value(), IpAddress{router6}, 53));
    auto peer = f.udp.peer(connected.value());
    CHECK(peer && peer.value().associated && peer.value().address == router6);
    CHECK(f.udp.binding(connected.value()).value().address == self6);
    // An off-link unicast destination needs a route.
    wire::Ipv6 remote{0x20, 0x01, 0x0d, 0xb8};
    remote[15] = 9;
    CHECK(!f.udp.connect(connected.value(), IpAddress{remote}, 53));
    CHECK(f.udp.disconnect(connected.value()));
    CHECK(f.udp.binding(connected.value()).value().address.v6());
}

void ipv4_through_interface()
{
    Fixture f;
    auto socket = f.udp.open();
    CHECK(socket);
    CHECK(f.udp.bind(socket.value(), IpAddress{self4}, 6000));
    auto packet = udp4(router4, self4, 6000);
    auto queued = f.udp.deliver(packet);
    CHECK(queued && queued.value().kind == net::NativeUdpFrameKind::udp_queued);
    CHECK(f.udp.peek(socket.value()).value().source == router4);
    // Any routable IPv4 peer is admitted, through the gateway.
    std::array<std::byte, net::NativeUdpService::frame_capacity> frame{};
    auto built = f.udp.build_datagram(socket.value(), IpAddress{93, 184, 216, 34}, 53, payload, frame);
    CHECK(built && built.value() == 60);
    auto eth = wire::ethernet({frame.data(), built.value()});
    CHECK(eth && eth.value().destination == router_mac);
    built = f.udp.build_datagram(socket.value(), IpAddress{224, 0, 0, 1}, 53, payload, frame);
    CHECK(built && built.value() == 60);
    eth = wire::ethernet({frame.data(), built.value()});
    CHECK(eth && (eth.value().destination == wire::Mac{1, 0, 94, 0, 0, 1}));
    auto multicast = wire::ipv4(eth.value().payload);
    CHECK(multicast && multicast.value().ttl == 1 && wire::udp(multicast.value()));
}

// Port unreachable for a connected socket's datagram (Linux __udp4_lib_err):
// only a hard error on a connected socket is kept, and it is reported once.
void icmp_refusal()
{
    Fixture f;
    const IpAddress peer{93, 184, 216, 34}, self{self4};
    auto connected = f.udp.open();
    CHECK(connected && f.udp.connect(connected.value(), peer, 53));
    const u16 port = f.udp.binding(connected.value()).value().port;
    auto other = f.udp.open();
    CHECK(other && f.udp.bind(other.value(), self, 7000));
    const wire::IcmpErrorClass refused{wire::IcmpErrorKind::refused, true, 0};
    // Soft errors, unconnected sockets and other peers are not told.
    auto soft = f.udp.icmp_error(self, port, peer, 53, {wire::IcmpErrorKind::host_unreachable, false, 0});
    CHECK(soft && !soft.value());
    auto unconnected = f.udp.icmp_error(self, 7000, peer, 53, refused);
    CHECK(unconnected && !unconnected.value());
    auto elsewhere = f.udp.icmp_error(self, port, peer, 54, refused);
    CHECK(elsewhere && !elsewhere.value());
    const auto before = f.udp.readiness(connected.value());
    CHECK(before && !before.value().error);
    (void)f.udp.take_changed([](u32) {});
    auto taken = f.udp.icmp_error(self, port, peer, 53, refused);
    CHECK(taken && taken.value());
    const auto after = f.udp.readiness(connected.value());
    CHECK(after && after.value().error && after.value().sequence != before.value().sequence);
    CHECK(!after.value().may_wait(after.value().sequence));
    // The socket is reported changed, so its waiters are woken.
    usize woken = 0;
    u32 seen = 0;
    CHECK(
        f.udp.take_changed(
            [&](u32 handle)
            {
                ++woken;
                seen = handle;
            }
        ) == 1
        && woken == 1 && seen == connected.value()
    );
    // The next send fails with it and the one after goes out.
    std::array<std::byte, net::NativeUdpService::frame_capacity> frame{};
    auto failed = f.udp.build_datagram(connected.value(), peer, 53, payload, frame);
    CHECK(!failed && failed.status().code() == StatusCode::connection_refused);
    CHECK(!f.udp.readiness(connected.value()).value().error);
    CHECK(f.udp.build_datagram(connected.value(), peer, 53, payload, frame));
    // A receiver takes it the same way, once.
    taken = f.udp.icmp_error(self, port, peer, 53, refused);
    CHECK(taken && taken.value());
    CHECK(f.udp.take_error(connected.value()).code() == StatusCode::connection_refused);
    CHECK(f.udp.take_error(connected.value()));
    CHECK(f.udp.take_error(0xdead).code() == StatusCode::bad_descriptor);
}
} // namespace

int main()
{
    colliding_ports();
    shared_binds();
    reuse_port();
    bursts();
    ipv6_sockets();
    ipv4_through_interface();
    icmp_refusal();
    std::printf("PASS net udp scope=model checks=%zu\n", checks);
}

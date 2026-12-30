// Control packets cross the Ethernet filter and wire codecs before delivery.
#include <ok/net/native_udp.hpp>
#include <ok/net/native_udp_poll.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace
{
using namespace ok;
using namespace ok::net;
using V4 = wire::Ipv4Family;
using V6 = wire::Ipv6Family;
constexpr wire::Mac self{2, 1, 2, 3, 4, 5}, peer{2, 6, 7, 8, 9, 10};
constexpr wire::Ipv4 local{192, 0, 2, 2}, remote{192, 0, 2, 1};
const auto own = wire::link_local_from_mac(self), router = wire::link_local_from_mac(peer);
using Frame = std::array<std::byte, 1514>;
usize checks;
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "NET6_CONTROL_FAIL line %d %s\n", __LINE__, #__VA_ARGS__);                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

template <class Protocol>
void too_big(NativeUdpService& udp, const typename Protocol::Address& from, const typename Protocol::Address& to)
{
    constexpr bool v4 = Protocol::version == 4;
    const auto h = udp.open(v4 ? Family::ipv4 : Family::ipv6).value();
    CHECK(udp.set_options(h, {.receive_error = true, .receive_error6 = true}));
    CHECK(udp.connect(h, to, 53));
    Frame original{}, frame{};
    std::array<std::byte, 1400> data{};
    data[0] = std::byte{19};
    auto built = wire::build_udp<Protocol>(original, from, to, udp.binding(h).value().port, 53, 1, 64, data);
    CHECK(built);
    auto offer = [&](usize n, u32 mtu, u8 code)
    {
        auto ip = std::span{frame}.subspan(14);
        auto error =
            wire::build_icmp<Protocol>(ip, to, from, 64, 0, v4 ? 3 : 2, code, mtu, std::span{original}.first(n));
        CHECK(error && wire::build_ethernet(frame, self, peer, Protocol::ethertype, error.value()));
        const auto incoming = udp.interface()->receive(frame, 1000);
        CHECK(incoming.family == (v4 ? Delivery::ipv4 : Delivery::ipv6));
        auto q = wire::icmp_quote<Protocol>(incoming.message);
        return q
               && udp.quoted_error<Protocol>(
                   incoming.message,
                   q.value(),
                   wire::classify_icmp_error<Protocol>(incoming.message),
                   to
               );
    };
    constexpr usize minimum = Protocol::header_size + 8;
    CHECK(!offer(minimum - 1, 1280, v4 ? 4 : 0));
    CHECK(!offer(minimum, 1500, v4 ? 4 : 0));
    if (!v4)
    {
        CHECK(!offer(minimum, 1280, 2));
    }
    original[Protocol::header_size + 5] ^= std::byte{1};
    CHECK(!offer(minimum, 1280, v4 ? 4 : 0));
    original[Protocol::header_size + 5] ^= std::byte{1};
    CHECK(udp.path_mtu(h).value() == 1500 && !udp.pop_error(h));
    CHECK(offer(minimum + 1, v4 ? 0 : 1280, v4 ? 4 : 0));
    CHECK(udp.path_mtu(h).value() == (v4 ? 1006 : 1280));
    const auto error = udp.pop_error(h);
    CHECK(error && error.value().offender == to && error.value().quoted == 1 && error.value().payload[0] == data[0]);
    CHECK(udp.close(h));
}

void queries(EthernetInterface& nic, NativeUdpService& udp)
{
    Frame frame{};
    auto ip = std::span{frame}.subspan(14);
    const auto a = udp.open().value(), b = udp.open(Family::ipv6).value();
    CHECK(udp.membership(a, Membership::join, {239, 0, 1, 2}));
    CHECK(udp.membership(b, Membership::join, wire::Ipv6{255, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 251}));
    auto drain = [&](u64 now, usize count)
    {
        CHECK(nic.tick(now) && nic.control_pending() == count);
        while (nic.control())
        {
            nic.pop_control();
        }
    };
    drain(1000, 2);
    drain(2000, 2);
    V4::header(ip, remote, {224, 0, 0, 1}, 2, 16, 1, 1);
    ip[0] = std::byte{0x46};
    wire::tcp_detail::be32(ip, 20, 0x94040000);
    wire::be16(ip, 10, 0);
    wire::be16(ip, 10, wire::checksum(ip.first(24)));
    auto body = ip.subspan(24, 12);
    body[0] = std::byte{17};
    body[1] = std::byte{100};
    wire::be16(body, 2, wire::checksum(body));
    CHECK(wire::build_ethernet(frame, {1, 0, 94, 0, 0, 1}, peer, 0x800, 36));
    CHECK(nic.receive(frame, 2001).family == Delivery::control);
    drain(2001, 1);
    // A switch that queries without an address of its own (RFC 4541 2.1.1).
    wire::tcp_detail::be32(ip, 12, 0);
    wire::be16(ip, 10, 0);
    wire::be16(ip, 10, wire::checksum(ip.first(24)));
    CHECK(nic.receive(frame, 2001).family == Delivery::control);
    drain(2001, 1);
    body[11] = std::byte{1};
    CHECK(nic.receive(frame, 2002).family == Delivery::none);
    drain(2002, 0);
    V6::header(ip, router, wire::all_nodes, 0, 36, 1, 0);
    wire::tcp_detail::be32(ip, 40, 0x3a000502);
    wire::tcp_detail::be32(ip, 44, 0x00000100);
    body = ip.subspan(48, 28);
    body[0] = std::byte{130};
    wire::be16(body, 4, 1000);
    wire::be16(body, 2, static_cast<u16>(~wire::sum(body, V6::icmp_initial(router, wire::all_nodes, 28))));
    CHECK(wire::build_ethernet(frame, wire::multicast_mac(wire::all_nodes), peer, 0x86dd, 76));
    CHECK(nic.receive(frame, 2003).family == Delivery::control);
    drain(2003, 1);
    ip[7] = std::byte{2};
    CHECK(nic.receive(frame, 2004).family == Delivery::none);
    drain(2004, 0);
}

void unreachable_router()
{
    EthernetInterface nic;
    CHECK(nic.configure({self, 1500, {}, true}));
    CHECK(nic.tick(0));
    nic.pop_control();
    CHECK(nic.tick(1000));
    nic.pop_control();
    std::array<std::byte, 16> body{};
    wire::be16(body, 8, 0x0101);
    for (usize i = 0; i < 6; ++i)
    {
        body[10 + i] = std::byte{peer[i]};
    }
    Frame frame{};
    auto ip = std::span{frame}.subspan(14);
    auto n = wire::build_icmp<V6>(ip, router, wire::all_nodes, 255, 0, 134, 0, 100, body);
    CHECK(n && wire::build_ethernet(frame, wire::multicast_mac(wire::all_nodes), peer, 0x86dd, n.value()));
    CHECK(nic.receive(frame, 1000).family == Delivery::control);
    constexpr wire::Ipv6 destination{0x20, 1, 0xd, 0xb8, 0, 1};
    CHECK(nic.routable(destination));
    n = wire::build_udp<V6>(ip, own, destination, 5000, 53, 0, 64, {});
    CHECK(n && nic.output(frame, n.value()).value());
    for (u64 time : {6000, 7000, 8000})
    {
        CHECK(nic.tick(time) && nic.control());
        CHECK(nic.neighbours().find(router)->state == NeighbourState::probe);
        nic.pop_control();
    }
    CHECK(nic.tick(9000) && !nic.neighbours().find(router) && !nic.routable(destination));
}

Frame advertise(std::span<const std::byte> options)
{
    Frame frame{};
    auto n = wire::build_icmp<V6>(
        std::span{frame}.subspan(14),
        router,
        wire::all_nodes,
        255,
        0,
        134,
        0,
        1800,
        [&]
        {
            static std::array<std::byte, 136> body{};
            body = {};
            std::copy(options.begin(), options.end(), body.begin() + 8);
            return wire::Bytes{body.data(), 8 + options.size()};
        }()
    );
    CHECK(n && wire::build_ethernet(frame, wire::multicast_mac(wire::all_nodes), peer, 0x86dd, n.value()));
    return frame;
}

void ready(EthernetInterface& nic)
{
    CHECK(nic.configure({self, 1500, {}, true}) && nic.tick(0));
    nic.pop_control();
    CHECK(nic.tick(1000));
    nic.pop_control();
}

// An absent host is no reason to forget a router, here one that never told its link address.
void absent_host()
{
    EthernetInterface nic;
    ready(nic);
    CHECK(nic.receive(advertise({}), 1000).family == Delivery::control);
    constexpr wire::Ipv6 destination{0x20, 1, 0xd, 0xb8, 0, 1};
    CHECK(nic.routable(destination) && !nic.neighbours().find(router));
    auto absent = router;
    absent[15] ^= 1;
    Frame frame{};
    const auto n = wire::build_udp<V6>(std::span{frame}.subspan(14), own, absent, 5000, 53, 0, 64, {});
    CHECK(n && nic.output(frame, n.value()).value() == 0);
    for (u64 time = 1000; time < 6000; time += 1000)
    {
        CHECK(nic.tick(time));
        while (nic.control())
        {
            nic.pop_control();
        }
    }
    CHECK(!nic.neighbours().find(absent) && nic.neighbours().stats().failed == 1);
    CHECK(nic.routable(destination) && !nic.control_pending());
}

// A home network announces a local prefix beside the global one. Each destination gets its own kind.
void source_selection()
{
    EthernetInterface nic;
    ready(nic);
    std::array<std::byte, 128> prefixes{};
    constexpr std::array<wire::Ipv6, 4> announced{
        {{0xfd, 0x12, 0x34}, {0x20, 1, 0xd, 0xb8}, {0x20, 3, 0xd, 0xb8}, {0xfd, 0x56, 0x78}}
    };
    for (usize i = 0; i < announced.size(); ++i)
    {
        auto option = std::span{prefixes}.subspan(32 * i, 32);
        wire::be16(option, 0, 0x0304);
        wire::be16(option, 2, 0x40c0);
        wire::tcp_detail::be32(option, 4, 9000);
        wire::tcp_detail::be32(option, 8, 9000);
        for (usize j = 0; j < 8; ++j)
        {
            option[16 + j] = std::byte{announced[i][j]};
        }
    }
    CHECK(nic.receive(advertise(prefixes), 1000).family == Delivery::control);
    CHECK(nic.tick(1001));
    while (nic.control())
    {
        nic.pop_control();
    }
    CHECK(nic.tick(3000) && nic.routes6().size() == 6);
    const auto from = [&](const wire::Ipv6& destination) { return nic.source(destination).value()[1]; };
    CHECK(from({0x26, 6, 0x47}) == 1 && from({0x20, 3, 0xd, 0xb8, 0, 9}) == 3);
    CHECK(from({0xfd, 0x56, 0x78, 0, 0, 1}) == 0x56 && from({0xfd, 0x12, 0x34, 0, 0, 1}) == 0x12);
}

// A queued error is news for poll and the error queue. A receive goes on waiting for data.
void queued_errors(NativeUdpService& udp)
{
    const auto h = udp.open().value();
    CHECK(udp.set_options(h, {.receive_error = true}) && udp.connect(h, remote, 53));
    const auto port = udp.binding(h).value().port;
    const auto offer = [&](wire::IcmpErrorClass error)
    { return udp.icmp_error(local, port, remote, 53, error, remote, 3, 1).value(); };
    CHECK(offer({wire::IcmpErrorKind::host_unreachable, false}));
    const auto waiting = udp.readiness(h).value();
    CHECK(waiting.may_wait(waiting.sequence) && udp.peek(h).status().code() == StatusCode::would_block);
    const NativeUdpReceiveReadiness joined{waiting, {}};
    CHECK(
        (static_cast<u32>(native_udp_descriptor_readiness(joined, true, true, {}).value().events)
         & static_cast<u32>(posix::ReadyEvents::error))
    );
    CHECK(udp.pop_error(h) && !udp.readiness(h).value().queued_error);
    // A refusal also reaches an unconnected socket that asked for errors, once.
    CHECK(udp.disconnect(h));
    Frame frame{};
    CHECK(udp.build_datagram(h, remote, 53, {}, frame));
    CHECK(udp.icmp_error(local, udp.binding(h).value().port, remote, 53, {wire::IcmpErrorKind::refused, true}, remote)
              .value());
    CHECK(!udp.readiness(h).value().may_wait(udp.readiness(h).value().sequence));
    CHECK(udp.take_error(h).code() == StatusCode::connection_refused && udp.take_error(h));
    CHECK(udp.pop_error(h) && udp.close(h));
}

// Every reader of a shared port hears a broadcast.
void broadcasts(EthernetInterface& nic, NativeUdpService& udp)
{
    std::array<u32, 3> readers{};
    for (auto& h : readers)
    {
        h = udp.open().value();
        CHECK(udp.set_options(h, {.reuse_address = true}) && udp.bind(h, IpAddress{}, 6771));
    }
    for (const auto& to : {wire::Ipv4{255, 255, 255, 255}, wire::Ipv4{192, 0, 2, 255}})
    {
        Frame frame{};
        const auto n = wire::build_udp(std::span{frame}.subspan(14), remote, to, 6771, 6771, 1, 64, {});
        CHECK(n && wire::build_ethernet(frame, wire::broadcast_mac, peer, 0x800, n.value()));
        const auto received = nic.receive(frame, 3000);
        CHECK(received.family == Delivery::ipv4 && udp.deliver(received.packet));
        for (const auto h : readers)
        {
            CHECK(udp.peek(h) && udp.consume(h) && !udp.peek(h));
        }
    }
    for (const auto h : readers)
    {
        CHECK(udp.close(h));
    }
}
} // namespace

int main()
{
    EthernetInterface nic;
    NativeUdpService udp;
    CHECK(udp.attach_interface(nic) && udp.configure(NativeUdpLink{self, peer, local, remote}));
    CHECK(nic.tick(0));
    nic.pop_control();
    CHECK(nic.tick(1000));
    nic.pop_control();
    too_big<V4>(udp, local, remote);
    too_big<V6>(udp, own, router);
    queries(nic, udp);
    unreachable_router();
    absent_host();
    source_selection();
    queued_errors(udp);
    broadcasts(nic, udp);
    std::printf("PASS net6 wire controls checks=%zu\n", checks);
}

// Small fixed pools must reject new work or replace a predictable victim.
#include <ok/net/native_udp.hpp>

#include <cstdio>
#include <cstdlib>

namespace
{
using namespace ok;
using namespace ok::net;
constexpr wire::Ipv4 local{192, 0, 2, 2}, remote{192, 0, 2, 1};
usize checks;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "NET6_PRESSURE_FAIL line=%d %s\n", __LINE__, #__VA_ARGS__);                           \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

void reassembly()
{
    Ipv4Fragments table;
    std::array<std::byte, 28> packet{};
    const auto part = [&](u16 id, bool first, u64 now)
    {
        wire::Ipv4Family::header(packet, remote, local, 17, 8, 64, id);
        wire::be16(packet, 6, first ? 0x2000 : 1);
        wire::be16(packet, 10, 0);
        wire::be16(packet, 10, wire::checksum(std::span{packet}.first(20)));
        packet[20] = std::byte(id);
        auto ip = wire::ipv4(packet, true);
        CHECK(ip);
        return table.insert(packet, ip.value(), now);
    };
    for (u16 id = 1; id <= 5; ++id)
    {
        CHECK(part(id, true, id).value().empty());
    }
    for (u16 id = 2; id <= 5; ++id)
    {
        auto complete = part(id, false, 10);
        CHECK(complete && complete.value().size() == 36);
        CHECK(wire::byte(complete.value(), 20) == id && wire::byte(complete.value(), 28) == id);
        CHECK(wire::ipv4(complete.value()));
    }
    CHECK(part(1, false, 11).value().empty());
    CHECK(part(1, true, 30011).value().empty());
    CHECK(part(1, false, 30012).value().size() == 36);
}

void filters()
{
    Multicast table;
    const IpAddress group{232, 0, 0, 1};
    for (u8 i = 1; i <= 32; ++i)
    {
        CHECK(table.update(1, Membership::join, group, IpAddress{192, 0, 2, i}, 0));
    }
    CHECK(table.update(2, Membership::join, group, remote, 0).code() == StatusCode::no_space);
    CHECK(table.receivers(group, remote) == 1);
    table.close(1, 1);
    CHECK(table.update(2, Membership::join, group, remote, 1));
    CHECK(table.receivers(group, remote) == 2);
}

void datagrams()
{
    EthernetInterface nic;
    NativeUdpService udp;
    CHECK(udp.attach_interface(nic));
    CHECK(udp.configure(NativeUdpLink{{2, 1, 2, 3, 4, 5}, {2, 6, 7, 8, 9, 10}, local, remote}));
    const auto h = udp.open(Family::ipv6).value();
    const auto peer = IpAddress{remote}.named(Family::ipv6);
    NativeUdpService::Transfer::Buffer fallback{};
    NativeUdpService::Transfer transfer{udp, fallback};
    CHECK(transfer.send_buffer(h, peer, 1473).empty());
    CHECK(udp.set_options(h, {.discover = 0, .receive_error = true, .v6_only = false}));
    CHECK(transfer.send_buffer(h, wire::link_local_from_mac(nic.config().mac), 1473).empty());
    CHECK(transfer.send_buffer(h, IpAddress{127, 0, 0, 1}, 1473).empty());
    auto data = transfer.send_buffer(h, peer, 1473);
    CHECK(data.size() >= 1473);
    std::array<std::byte, 1514> frame{};
    CHECK(transfer.send(h, peer, 53, 1473, frame).value() == 0);
    CHECK(nic.control_pending() == 2);
    const auto port = udp.binding(h).value().port;
    std::array<std::byte, 80> quote{};
    for (u8 i = 0; i < 6; ++i)
    {
        quote.front() = std::byte{i};
        auto accepted =
            udp.icmp_error(local, port, remote, 53, {wire::IcmpErrorKind::refused, true}, remote, 3, 3, quote);
        CHECK(accepted && accepted.value());
    }
    for (u8 i = 2; i < 6; ++i)
    {
        auto error = udp.pop_error(h);
        CHECK(error && error.value().quoted == 64 && error.value().payload.front() == std::byte{i});
    }
    CHECK(udp.pop_error(h).status().code() == StatusCode::would_block);
    CHECK(!udp.readiness(h).value().error && !udp.readiness(h).value().queued_error);
}
} // namespace

int main()
{
    reassembly();
    filters();
    datagrams();
    std::printf("PASS net6 pressure checks=%zu\n", checks);
}

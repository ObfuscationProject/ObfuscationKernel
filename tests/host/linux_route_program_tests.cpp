// Guest byte streams and user copies only. No tool binary executes here.
#include <ok/user/linux_interface_ioctl.hpp>
#include <ok/user/linux_route_dump.hpp>

#include <cassert>
#include <cstdio>
#include <cstring>

namespace
{
using namespace ok;
namespace lu = abi::linux_user;
namespace lb = user::linux_bootstrap;
using Call = lu::TcpCall;

template <lu::Profile P>
void replay(bool busybox, u8 family)
{
    using L = lu::InterfaceIoctlLayout<P>;
    using M = lu::UnixMessageCodec<P>;
    constexpr usize name = 32, header = 64, vectors = 128, input = 256, output = 1024;
    constexpr auto w = M::word_bytes;
    constexpr u32 pid = 81;
    const bool v6 = family == 10;
    std::array<u8, output + 8192> mem{};
    net::EthernetInterface nic;
    assert(nic.configure({{2, 1, 2, 3, 4, 5}}));
    sched::RouteDump socket{.socket = true};
    const auto read = [&](u64 at, std::span<u8> bytes) -> Status
    {
        if (at >= mem.size() || bytes.size() > mem.size() - at)
        {
            return Status::fault();
        }
        std::copy_n(mem.begin() + at, bytes.size(), bytes.begin());
        return {};
    };
    const auto write = [&](u64 at, std::span<const u8> bytes) -> Status
    {
        if (at >= mem.size() || bytes.size() > mem.size() - at)
        {
            return Status::fault();
        }
        std::copy(bytes.begin(), bytes.end(), mem.begin() + at);
        return {};
    };
    const auto bind = [&](u32 wanted) { return lb::route_bind(socket, wanted, pid, [](auto) {}); };
    const auto put = [&](usize at, u64 n, usize size = 4) { L::store(mem, at, size, n); };
    put(name, 16, 2);
    if (!busybox)
    {
        const auto i = static_cast<usize>(P);
        for (auto option : {lu::tcp_so_sndbuf[i], lu::tcp_so_rcvbuf[i]})
        {
            put(input, 1 << 20);
            assert(!lb::route_option<P>(socket, true, {3, lu::tcp_sol_socket[i], option, input, 4}, read, write));
        }
        for (u32 option : {10, 11, 12})
        {
            put(input, 1);
            assert(!lb::route_option<P>(socket, true, {3, 270, option, input, 4}, read, write));
            put(16, 4);
            assert(!lb::route_option<P>(socket, false, {3, 270, option, output, 16}, read, write));
            assert(L::load_int(mem, output) == 1 && L::load_int(mem, 16) == 4);
        }
        put(input, 5);
        assert(!lb::route_option<P>(socket, true, {3, 270, 1, input, 4}, read, write) && socket.groups == 16);
        assert(!lb::route_option<P>(socket, true, {3, 270, 2, input, 4}, read, write) && !socket.groups);
        put(input, 0);
        assert(lb::route_option<P>(socket, true, {3, 270, 1, input, 4}, read, write) == -22);
    }
    assert(!lb::route_name<P>(socket, Call::bind, {3, name, 12}, read, write, bind));
    put(16, 12);
    assert(!lb::route_name<P>(socket, Call::getsockname, {3, name, 16}, read, write, bind));
    assert(L::load_int(mem, name + 4) == pid);
    put(name + 4, 0);
    put(header, name, w);
    put(header + M::name_length_offset, 12);
    put(header + M::vectors_offset, vectors, w);
    u32 seq = 500;
    usize size{};
    const auto start = [&](u16 type, u16 flags, usize length, u8 af)
    {
        std::fill(mem.begin() + input, mem.begin() + output, 0);
        size = length;
        put(input + 4, type, 2);
        put(input + 6, flags, 2);
        put(input + 8, ++seq);
        mem[input + 16] = af;
    };
    const auto attr = [&](u16 type, std::span<const u8> bytes)
    {
        put(input + size, 4 + bytes.size(), 2);
        put(input + size + 2, type, 2);
        std::copy(bytes.begin(), bytes.end(), mem.begin() + input + size + 4);
        size += (bytes.size() + 7) & ~usize{3};
    };
    const auto word = [&](u16 type, u32 n)
    {
        std::array<u8, 4> bytes{};
        L::store_int(bytes, 0, n);
        attr(type, bytes);
    };
    const auto exchange = [&](bool admin = true)
    {
        auto io = [&](Call call, const std::array<u64, 6>& a)
        { return lb::route_io<P>(socket, nic, nullptr, admin, call, a, read, write); };
        put(input, size);
        const bool dump = L::load16(mem, input + 6) == 0x301;
        const bool split = busybox && L::load16(mem, input + 4) == 30;
        if (dump && !split)
        {
            assert(io(Call::sendto, {3, input, size, 0, name, 12}) == static_cast<i64>(size));
        }
        else
        {
            put(header + M::vector_count_offset, split ? 2 : 1, w);
            put(vectors, input, w);
            put(vectors + w, split ? 16 : size, w);
            put(vectors + 2 * w, input + 16, w);
            put(vectors + 3 * w, size - 16, w);
            assert(io(Call::sendmsg, {3, header, 0}) == static_cast<i64>(size));
        }
        put(header + M::vector_count_offset, 1, w);
        put(vectors, output, w);
        put(vectors + w, 0, w);
        i64 expected = 8192;
        if (!busybox)
        {
            expected = io(Call::recvmsg, {3, header, 34});
            assert(expected >= 20 && expected <= 8192);
        }
        put(vectors + w, expected, w);
        const auto received = io(Call::recvmsg, {3, header, 0});
        assert(received >= 20 && (busybox || received == expected) && !socket.ready());
        assert(L::load16(mem, name) == 16 && !L::load(mem, name + 4, 8) && !L::load_int(mem, header + M::flags_offset));
        const auto reply = std::span<const u8>{mem}.subspan(output, received);
        for (usize i = 0; i < reply.size();)
        {
            const auto length = L::load(reply, i, 4);
            assert(length >= 16 && length <= reply.size() - i);
            assert(L::load(reply, i + 8, 4) == seq && L::load(reply, i + 12, 4) == pid);
            i += (length + 3) & ~usize{3};
            assert(i <= reply.size());
        }
        return reply;
    };
    auto ack = [&](i32 code = 0, bool admin = true)
    {
        auto reply = exchange(admin);
        assert(L::load16(reply, 4) == 2 && L::load_int(reply, 16) == code);
        assert(!std::memcmp(reply.data() + 20, mem.data() + input, 16));
    };
    auto dump = [&](u16 type, u8 af)
    {
        start(type, 0x301, busybox && type != 30 ? 20 : type == 18 ? 32 : type == 22 ? 24 : 28, af);
        if (!busybox && type == 18)
        {
            word(29, 9);
        }
        if (!busybox && type == 26)
        {
            mem[input + 20] = 254;
        }
        auto reply = exchange();
        assert(L::load16(reply, reply.size() - 16) == 3);
        for (usize i = 0; i < reply.size() - 20; i += L::load(reply, i, 4))
        {
            assert(L::load16(reply, i + 4) == type - 2 && L::load16(reply, i + 6) == 2);
            if (type != 18 && af)
            {
                assert(reply[i + 16] == af);
            }
        }
        return reply;
    };
    auto links = [&]()
    {
        auto reply = dump(18, 0);
        assert(L::load_int(reply, 20) == 1 && std::memcmp(reply.data() + 36, "eth0", 5) == 0);
    };
    links();
    dump(22, v6 ? 10 : 0);
    dump(18, 17);
    constexpr std::array<u8, 5> eth{'e', 't', 'h', '0', 0};
    for (const bool up : {false, true})
    {
        if (busybox)
        {
            auto ioctl = [&](lu::InterfaceIoctl op)
            { return user::native::linux_interface_ioctl<P>(nic, true, op, input, read, write); };
            std::copy(eth.begin(), eth.end(), mem.begin() + input);
            assert(!ioctl(lu::InterfaceIoctl::get_flags));
            const auto flags = L::load16(mem, input + 16);
            assert(bool(flags & 1) != up);
            put(input + 16, (flags & ~1u) | up, 2);
            assert(!ioctl(lu::InterfaceIoctl::set_flags));
        }
        else
        {
            start(18, 1, 32, 0);
            attr(3, eth);
            word(29, 9);
            const auto one = exchange();
            assert(
                L::load16(one, 4) == 16 && !L::load16(one, 6) && L::load(one, 0, 4) == one.size()
                && L::load_int(one, 20) == 1
            );
            start(16, 5, 32, 0);
            put(input + 20, 1);
            put(input + 24, up);
            put(input + 28, 1);
            ack(-1, false);
            assert(nic.up() != up);
            ack();
        }
        assert(nic.up() == up);
    }
    const net::wire::Ipv4 local4{192, 0, 2, 5};
    const net::wire::Ipv6 local6{0x20, 1, 0xd, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5};
    const auto local = v6 ? std::span<const u8>{local6} : std::span<const u8>{local4};
    auto address = [&](bool add)
    {
        links();
        start(add ? 20 : 21, add ? 0x605 : 5, 24, family);
        mem[input + 17] = v6 ? 64 : 24;
        put(input + 20, 1);
        attr(2, local);
        if (add)
        {
            if (v6)
            {
                mem[input + 18] = 2; // NODAD makes the source usable immediately.
            }
            attr(1, local);
        }
        ack();
    };
    address(true);
    links();
    auto addresses = dump(22, v6 ? 10 : 0);
    assert(std::search(addresses.begin(), addresses.end(), local.begin(), local.end()) != addresses.end());
    const auto route = [&](u16 flags, u8 last, i32 code = 0)
    {
        links();
        const bool remove = flags == 5;
        start(remove ? 25 : 24, flags, 28, family);
        mem[input + 20] = 254;
        mem[input + 21] = remove ? 0 : 3;
        mem[input + 22] = remove ? 255 : 0;
        mem[input + 23] = remove ? 0 : 1;
        if (v6)
        {
            attr(5, net::wire::Ipv6{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, last});
        }
        else
        {
            attr(5, net::wire::Ipv4{192, 0, 2, last});
        }
        word(6, 100);
        word(4, 1);
        ack(code);
    };
    route(0x605, 1);
    route(0x605, 1, -17);
    route(0x505, 2);
    links();
    assert(dump(26, family).size() > 20);
    assert(
        v6 ? nic.routes6().lookup({}, 0).value().next_hop[15] == 2
           : nic.routes4().lookup({}, 0).value().next_hop[3] == 2
    );
    auto rules = dump(34, family);
    assert(rules.size() == (v6 ? 2u : 3u) * 44 + 20 && rules[20] == 255 && rules[64] == 254);
    assert(L::load_int(rules, 44 + 32) == 32766 && (v6 || rules[108] == 253));
    const auto lookup = [&]()
    {
        start(26, 1, 28, family);
        mem[input + 17] = v6 ? 128 : 32;
        put(input + 24, 0x1000);
        if (v6)
        {
            attr(1, net::wire::Ipv6{0x20, 1, 0xd, 0xb9});
        }
        else
        {
            attr(1, net::wire::Ipv4{203, 0, 113, 4});
        }
        word(25, 1000);
    };
    lookup();
    auto one = exchange(false);
    const usize stride = local.size() + 4;
    assert(L::load16(one, 4) == 24 && !L::load16(one, 6) && one[17] == local.size() * 8 && one[20] == 254);
    assert(L::load16(one, 30 + stride) == 5 && one[27 + 2 * stride] == 2 && L::load16(one, 30 + 2 * stride) == 7);
    assert(std::equal(local.begin(), local.end(), one.begin() + 32 + 2 * stride));
    assert(
        L::load16(one, 30 + 3 * stride) == 4 && L::load_int(one, 32 + 3 * stride) == 1 && one.size() == 36 + 3 * stride
    );
    const net::wire::Mac mac{2, 1, 2, 3, 4, 6};
    auto neighbor = local6;
    neighbor.back() = 7;
    const net::wire::Ipv4 neighbor4{192, 0, 2, 7};
    const auto target = v6 ? std::span<const u8>{neighbor} : std::span<const u8>{neighbor4};
    start(28, 0x605, 28, family);
    put(input + 20, 1);
    put(input + 24, 128, 2);
    attr(1, target);
    attr(2, mac);
    ack(-1, false);
    ack();
    ack(-17);
    auto nd = dump(30, family);
    assert(L::load16(nd, 24) == 128 && std::equal(mac.begin(), mac.end(), nd.begin() + 36 + target.size()));
    start(28, 0x105, 28, family);
    put(input + 20, 1);
    put(input + 24, 4, 2);
    attr(1, target);
    attr(2, mac);
    ack();
    assert(L::load16(dump(30, family), 24) == 4);
    start(29, 5, 28, family);
    put(input + 20, 1);
    attr(1, target);
    ack();
    ack(-2);
    route(5, 2);
    route(5, 2, -3);
    lookup();
    ack(P == lu::Profile::mips ? -128 : -101, false);
    address(false);
    links();
    assert(dump(30, v6 ? 10 : 0).size() == 20);
    if (v6)
    {
        namespace wire = net::wire;
        using N = lb::RouteNotifications<P>;
        sched::DescriptionStore::RouteMonitor monitor{};
        N::subscription(monitor, nic, 0, 1024);
        const wire::Mac mac{2, 3, 4, 5, 6, 7};
        const auto router = wire::link_local_from_mac(mac);
        std::array<std::byte, 128> frame{};
        std::array<std::byte, 16> body{};
        body[8] = body[9] = std::byte{1};
        std::memcpy(body.data() + 10, mac.data(), mac.size());
        auto ip = wire::build_icmp<
            wire::Ipv6Family>(std::span{frame}.subspan(14), router, wire::all_nodes, 255, 0, 134, 0, 1, body);
        assert(ip);
        auto link =
            wire::build_ethernet(frame, wire::multicast_mac(wire::all_nodes), mac, wire::ethertype_ipv6, ip.value());
        assert(link && nic.receive(std::span{frame}.first(link.value()), 0).family == net::Delivery::control);
        auto event = [&](u16 type)
        {
            usize count = 0;
            N::changes(
                monitor,
                nic,
                [&](u32 group, std::span<const u8> msg)
                {
                    assert(group == 1024 && L::load16(msg, 4) == type && msg[21] == 9);
                    ++count;
                }
            );
            assert(count == 1);
        };
        event(24);
        auto nd = dump(30, 10);
        assert(L::load16(nd, 24) == 4 && nd[26] == 128 && L::load16(nd, 50) == 2);
        assert(
            std::equal(router.begin(), router.end(), nd.begin() + 32)
            && std::equal(mac.begin(), mac.end(), nd.begin() + 52)
        );
        assert(nic.tick(1000));
        event(25);
        N::subscription(monitor, nic, 1024, 0);
    }
    net::EthernetInterface seeded;
    assert(seeded.configure(
        {{2, 1, 2, 3, 4, 5},
         1500,
         net::Ipv4Configuration{local4, 24, net::wire::Ipv4{192, 0, 2, 1}, net::wire::Mac{2, 3, 4, 5, 6, 7}}}
    ));
    lb::RouteReply<P> neighbours;
    neighbours.encode({.type = 30, .family = 2}, seeded);
    const auto& arp = neighbours.bytes;
    assert(L::load16(arp, 24) == 128 && L::load16(arp, 30) == 1 && L::load16(arp, 38) == 2);
    start(18, 1, 32, 0);
    put(input + 20, 99);
    ack(-19);
    start(18, 0x301, 32, 0);
    word(29, 1);
    put(input + 32, 12, 2);
    ack(-22);
    start(16, 5, 32, 0);
    put(input + 20, 1);
    put(input + 28, 2);
    ack(P == lu::Profile::mips ? -122 : -95);
    assert(nic.up());
    socket.clear();
}
} // namespace

int main()
{
    for (bool busybox : {true, false})
    {
        for (u8 family : {2, 10})
        {
            replay<lu::Profile::x86_64>(busybox, family);
            replay<lu::Profile::i386>(busybox, family);
            replay<lu::Profile::mips>(busybox, family);
        }
    }
    std::puts("PASS BusyBox and iproute2 route socket replays scope=model profiles=3");
}

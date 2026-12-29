// Model requests in guest byte order. No syscall or NIC runs here.
#include <ok/user/linux_route_dump.hpp>

#include <algorithm>
#include <cassert>
#include <cstdio>

namespace
{
using namespace ok;
namespace lu = abi::linux_user;
namespace lb = user::linux_bootstrap;

template <lu::Profile P>
void exercise()
{
    using L = lu::InterfaceIoctlLayout<P>;
    using Change = lb::RouteChangeRequest<P>;
    constexpr bool mips = P == lu::Profile::mips || P == lu::Profile::mips64;
    net::EthernetInterface nic;
    assert(nic.configure({{2, 1, 2, 3, 4, 5}}));
    sched::RouteDump::Buffer page{}, input{};
    sched::RouteDump socket{.socket = true, .buffer = &page};
    usize cursor{}, start{};
    auto begin = [&](u16 type, u16 flags, u8 family, u8 prefix)
    {
        start = cursor;
        cursor += type < 24 ? 24 : 28;
        L::store16(input, start + 4, type);
        L::store16(input, start + 6, flags);
        L::store_int(input, start + 8, 123 + start);
        L::store_int(input, start + 12, 47);
        input[start + 16] = family;
        input[start + 17] = prefix;
        if (type < 24)
        {
            L::store_int(input, start + 20, 1);
        }
        else
        {
            input[start + 20] = 254;
            input[start + 21] = 4;
            input[start + 23] = 1;
        }
        L::store_int(input, start, cursor - start);
    };
    auto attr = [&](u16 id, std::span<const u8> bytes)
    {
        L::store16(input, cursor, bytes.size() + 4);
        L::store16(input, cursor + 2, id);
        std::copy(bytes.begin(), bytes.end(), input.begin() + cursor + 4);
        cursor += Change::align(bytes.size() + 4);
        L::store_int(input, start, cursor - start);
    };
    auto scalar = [&](u16 id, u32 value)
    {
        std::array<u8, 4> bytes{};
        L::store_int(bytes, 0, value);
        attr(id, bytes);
    };
    auto send = [&](bool admin = true)
    {
        socket.queued = 0;
        std::copy_n(input.begin(), cursor, page.end() - cursor);
        return Change::send(socket, nic, cursor, admin, 47);
    };
    auto check = [&](i32 expected, bool admin = true)
    {
        assert(send(admin) == static_cast<i64>(cursor));
        const auto len = expected ? cursor - start : 16;
        assert(socket.queued == 20 + len);
        assert(L::load_int(page, 0) == static_cast<i32>(socket.queued));
        assert(L::load16(page, 4) == 2 && L::load16(page, 6) == (expected ? 0 : 256));
        assert(L::load_int(page, 8) == static_cast<i32>(123 + start) && L::load_int(page, 12) == 47);
        assert(L::load_int(page, 16) == expected);
        assert(std::equal(input.begin() + start, input.begin() + start + len, page.begin() + 20));
        assert(Change::send(socket, nic, cursor, true, 47) == -16);
    };
    auto reset = [&]()
    {
        input = {};
        cursor = 0;
        socket.queued = 0;
    };
    const net::wire::Ipv6 ip{0x20, 1, 0xdb, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7},
        gw{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const net::wire::Ipv4 v4{192, 0, 2, 7}, router{192, 0, 2, 1};
    constexpr u16 add = 0x605, replace = 0x105;
    begin(20, add, 10, 64);
    attr(1, ip);
    attr(2, ip);
    check(-1, false);
    assert(nic.routes6().size() == 1);
    check(0);
    check(-17);
    assert(nic.routes6().size() == 2 && !nic.local(ip));
    L::store16(input, 6, replace);
    scalar(8, 514);
    std::array<u8, 16> cache{};
    L::store_int(cache, 0, 6);
    L::store_int(cache, 4, 5);
    attr(6, cache);
    check(-22);
    L::store_int(input, cursor - 16, 3);
    check(0);
    assert(nic.routes6().size() == 1 && nic.local(ip));
    lb::RouteReply<P> addresses;
    addresses.encode({.type = 22, .family = 10}, nic);
    assert(addresses.bytes[18] == 192 && addresses.bytes[64 + 18] == 2);
    assert(L::load_int(addresses.bytes, 64 + 48) == 514 && L::load_int(addresses.bytes, 64 + 56) == 3);
    reset();
    begin(21, 5, 10, 64);
    input[18] = 0xc8;
    attr(1, ip);
    check(-1, false);
    assert(nic.local(ip));
    check(0);
    check(mips ? -126 : -99);
    reset();
    begin(24, replace, 10, 0);
    attr(5, gw);
    scalar(4, 1);
    scalar(6, 70);
    check(-2);
    L::store16(input, 6, add);
    check(-1, false);
    check(0);
    check(-17);
    L::store16(input, 6, replace);
    input[47] = 2;
    check(0);
    assert(nic.routes6().lookup({}, 0).value().next_hop[15] == 2);
    input[32] = 0x20;
    check(mips ? -128 : -101);
    assert(nic.routes6().lookup({}, 0).value().next_hop[15] == 2);
    input[32] = 0xfe;
    L::store16(input, 4, 25);
    L::store16(input, 6, 5);
    check(-1, false);
    check(0);
    check(-3);
    reset();
    begin(20, add, 2, 24);
    attr(2, v4);
    attr(1, v4);
    attr(3, std::array<u8, 5>{'e', 't', 'h', '0', 0});
    attr(4, net::wire::Ipv4{192, 0, 2, 255});
    begin(24, add, 2, 0);
    scalar(15, 254);
    attr(5, router);
    scalar(4, 1);
    L::store16(input, cursor - 8, 9);
    check(-22);
    assert(!nic.config().ipv4);
    L::store16(input, cursor - 8, 8);
    L::store_int(input, start, cursor - start + 1);
    assert(send() == -22 && !nic.config().ipv4);
    L::store_int(input, start, cursor - start);
    assert(send() == static_cast<i64>(cursor) && socket.queued == 72);
    assert(
        L::load_int(page, 16) == 0 && L::load_int(page, 52) == 0
        && L::load_int(page, 44) == static_cast<i32>(123 + start)
    );
    assert(nic.config().ipv4->gateway == router);
    assert(nic.set_up(false) && nic.set_up(true) && nic.config().ipv4->gateway == router);
    lb::RouteReply<P> routes;
    routes.encode({.type = 26, .family = 2}, nic);
    assert(routes.bytes[16] == 2 && L::load16(routes.bytes, 4) == 24);
    reset();
    begin(20, add, 2, 24);
    attr(2, net::wire::Ipv4{192, 0, 2, 9});
    check(-28);
    reset();
    begin(24, 0x505, 2, 0);
    attr(5, net::wire::Ipv4{192, 0, 2, 9});
    check(0);
    assert(nic.config().ipv4->gateway->back() == 9);
    L::store16(input, 4, 25);
    L::store16(input, 6, 5);
    check(-1, false);
    check(0);
    check(-3);
    reset();
    begin(21, 1, 2, 24);
    attr(2, v4);
    assert(send() == static_cast<i64>(cursor) && !socket.queued && !nic.config().ipv4);
    check(mips ? -126 : -99);
    reset();
    begin(20, add, 2, 24);
    attr(2, v4);
    L::store_int(cache, 0, 1);
    L::store_int(cache, 4, 2);
    attr(6, cache);
    check(0);
    assert(nic.tick(1000) && nic.ipv4_address() == v4);
    lb::RouteReply<P> finite;
    finite.encode({.type = 22, .family = 2}, nic);
    assert(finite.bytes[18] == 32 && L::load_int(finite.bytes, 48) == 1);
    assert(nic.tick(2000) && !nic.ipv4_address());
    reset();
    begin(20, add, 10, 64);
    attr(1, v4);
    check(-22);
    reset();
    begin(20, add, 10, 64);
    attr(1, ip);
    scalar(88, 1);
    check(mips ? -122 : -95);
    reset();
    begin(24, add, 2, 32);
    attr(1, v4);
    scalar(4, 3);
    check(-19);
    L::store16(input, 6, 0x805);
    check(mips ? -122 : -95);
    reset();
    for (usize i = 0; i < 75; ++i)
    {
        begin(20, add, 10, 64);
        attr(1, ip);
    }
    assert(send() == -105 && nic.routes6().size() == 1);
    reset();
    begin(20, add, 10, 128);
    attr(1, ip);
    std::array<u8, 512> memory{};
    std::copy_n(input.begin(), cursor, memory.begin() + 16);
    L::store16(memory, 256, 16);
    std::array<u64, 6> args{4, 16, cursor, 0, 256, 12};
    sched::RouteDump pending{.socket = true};
    auto exchange = [&](bool sending, bool admin = true)
    {
        const auto read = [&](u64 ptr, std::span<u8> bytes)
        {
            if (ptr >= memory.size() || bytes.size() > memory.size() - ptr)
            {
                return false;
            }
            std::copy_n(memory.begin() + ptr, bytes.size(), bytes.begin());
            return true;
        };
        const auto write = [&](u64 ptr, std::span<const u8> bytes)
        {
            if (ptr >= memory.size() || bytes.size() > memory.size() - ptr)
            {
                return false;
            }
            std::copy(bytes.begin(), bytes.end(), memory.begin() + ptr);
            return true;
        };
        return lb::route_transfer<P>(pending, nic, nullptr, sending, admin, 47, args, read, write);
    };
    args[5] = 11;
    assert(exchange(true) == -22);
    args[5] = 12;
    args[4] = 510;
    assert(exchange(true) == -14);
    args[4] = 256;
    L::store_int(memory, 264, 1);
    assert(exchange(true) == -95);
    L::store_int(memory, 264, 0);
    args[1] = 500;
    assert(exchange(true) == -14);
    args[1] = 16;
    args[3] = 1;
    assert(exchange(true) == -95);
    args[3] = 0;
    assert(exchange(true, false) == static_cast<i64>(cursor));
    args = {4, 128, 20, 34, 300, 320};
    L::store_int(memory, 320, 12);
    assert(exchange(false) == static_cast<i64>(cursor + 20) && pending.queued);
    assert(
        L::load_int(memory, 144) == -1 && L::load16(memory, 300) == 16 && L::load_int(memory, 304) == 0
        && L::load_int(memory, 320) == 12
    );
    args[3] = 0;
    args[1] = 510;
    assert(exchange(false) == -14 && pending.queued);
    args[1] = 128;
    assert(exchange(false) == 20 && !pending.queued && exchange(false) == -11);
    args = {4, 16, cursor, 0, 256, 12};
    assert(exchange(true) == static_cast<i64>(cursor) && exchange(true) == -16);
    args = {4, 128, 36, 0, 0, 0};
    assert(exchange(false) == 36 && L::load_int(memory, 144) == 0);
    sched::release_file_page(pending.pool, pending.buffer);
    assert(nic.remove_ipv6(ip, 128));
    reset();
    begin(20, add, 10, 64);
    attr(1, ip);
    attr(1, ip);
    check(-22);
    reset();
    begin(20, add, 10, 64);
    attr(1, ip);
    begin(20, add, 10, 128);
    attr(1, gw);
    L::store_int(cache, 0, 5);
    L::store_int(cache, 4, 3);
    attr(6, cache);
    check(-22);
    assert(nic.routes6().size() == 1);
    reset();
    begin(20, add, 10, 64);
    attr(1, ip);
    for (usize i = 0; i < 15; ++i)
    {
        auto prefix = ip;
        prefix[7] = i + 1;
        assert(nic.add_route6(prefix, 64, {}, 1));
    }
    check(mips ? -132 : -105);
    assert(nic.routes6().size() == 16);
    reset();
    begin(22, 0x301, 10, 0);
    assert(send() == 24 && socket.type == 22 && socket.sequence == 123);
}
} // namespace

int main()
{
    exercise<lu::Profile::i386>();
    exercise<lu::Profile::x86_64>();
    exercise<lu::Profile::aarch64>();
    exercise<lu::Profile::arm32>();
    exercise<lu::Profile::rv64>();
    exercise<lu::Profile::rv32>();
    exercise<lu::Profile::loongarch64>();
    exercise<lu::Profile::mips>();
    exercise<lu::Profile::mips64>();
    exercise<lu::Profile::ppc>();
    std::puts("PASS rtnetlink changes scope=model profiles=10");
}

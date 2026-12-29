#pragma once
#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/core/kernel.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/user/linux_route_change.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::linux_bootstrap
{
// One link dump and one address dump fit in musl's receive buffer independently.
template <abi::linux_user::Profile P>
struct RouteReply
{
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    std::array<u8, 16 * (92 + 60) + 20> bytes{};
    usize start{}, size{};

    void begin(u16 type, u32 sequence, usize payload)
    {
        start = size;
        size += 16 + payload;
        L::store16(bytes, start + 4, type);
        L::store16(bytes, start + 6, 2);
        L::store(bytes, start + 8, 4, sequence);
    }

    void attribute(u16 type, std::span<const u8> value)
    {
        L::store16(bytes, size, static_cast<u16>(4 + value.size()));
        L::store16(bytes, size + 2, type);
        for (usize i = 0; i < value.size(); ++i)
        {
            bytes[size + 4 + i] = value[i];
        }
        size += (value.size() + 7) & ~usize{3};
    }

    void finish()
    {
        L::store(bytes, start, 4, size - start);
    }

    void encode(const sched::RouteDump& request, const net::EthernetInterface& nic)
    {
        constexpr std::array<u8, 5> ethernet{'e', 't', 'h', '0', 0};
        constexpr std::array<u8, 3> loop{'l', 'o', 0};
        const auto link = [&](bool local)
        {
            begin(16, request.sequence, 16);
            L::store16(bytes, start + 18, local ? 772 : 1);
            L::store(bytes, start + 20, 4, local ? 2 : nic.index);
            L::store(bytes, start + 24, 4, local ? 0x49 : (nic.up() ? 0x1043 : 0x1002));
            attribute(3, local ? std::span<const u8>{loop} : std::span<const u8>{ethernet});
            attribute(1, local ? net::wire::Mac{} : nic.config().mac);
            if (!local)
            {
                attribute(2, net::wire::Mac{255, 255, 255, 255, 255, 255});
            }
            finish();
        };
        const auto address = [&](u32 index, u8 prefix, std::span<const u8> ip, u8 scope)
        {
            begin(20, request.sequence, 8);
            bytes[start + 16] = ip.size() == 4 ? 2 : 10;
            bytes[start + 17] = prefix;
            bytes[start + 19] = scope;
            L::store(bytes, start + 20, 4, index);
            attribute(1, ip);
            if (ip.size() == 4)
            {
                attribute(2, ip);
                bytes[start + 18] = 128;
            }
        };
        const auto seconds = [&](u64 until) -> u32
        {
            return until == ~u64{0} ? ~u32{0} : until <= nic.now() ? 0 : static_cast<u32>((until - nic.now()) / 1000);
        };
        if (request.type == 26)
        {
            const auto dump = [&](const auto& routes, u8 family)
            {
                routes.each(
                    [&](const auto& r)
                    {
                        begin(24, request.sequence, 12);
                        bytes[start + 16] = family;
                        bytes[start + 17] = r.length;
                        bytes[start + 20] = 254;
                        bytes[start + 21] = r.origin == net::RouteOrigin::router_advertisement ? 9
                                            : r.origin == net::RouteOrigin::configured         ? r.protocol
                                                                                               : 2;
                        bytes[start + 22] = r.gateway ? 0 : 253;
                        bytes[start + 23] = 1;
                        if (r.length)
                        {
                            attribute(1, r.prefix);
                        }
                        if (r.gateway)
                        {
                            attribute(5, *r.gateway);
                        }
                        std::array<u8, 4> word{};
                        L::store(word, 0, 4, nic.index);
                        attribute(4, word);
                        L::store(word, 0, 4, r.metric);
                        attribute(6, word);
                        if (r.expires != ~u64{0})
                        {
                            L::store(word, 0, 4, seconds(r.expires));
                            attribute(23, word);
                        }
                        finish();
                    }
                );
            };
            if (!request.family || request.family == 2)
            {
                dump(nic.routes4(), 2);
            }
            if (nic.config().ipv6 && (!request.family || request.family == 10))
            {
                dump(nic.routes6(), 10);
            }
        }
        else if (request.type == 68)
        {
            // Replay the current RTM_NEWNDUSEROPT records on demand.
            nic.each_server(
                [&](const auto& server)
                {
                    begin(68, request.sequence, 40);
                    bytes[start + 16] = 10;
                    L::store16(bytes, start + 18, 24);
                    L::store(bytes, start + 20, 4, nic.index);
                    bytes[start + 24] = 134;
                    bytes[start + 32] = 25;
                    bytes[start + 33] = 3;
                    for (usize i = 0; i < 4; ++i)
                    {
                        bytes[start + 36 + i] = static_cast<u8>(seconds(server.expires) >> (24 - 8 * i));
                    }
                    for (usize i = 0; i < 16; ++i)
                    {
                        bytes[start + 40 + i] = server.address[i];
                    }
                    attribute(1, server.router);
                    finish();
                }
            );
        }
        else if (request.type == 18)
        {
            if (nic.configured())
            {
                link(false);
            }
            link(true);
        }
        else
        {
            if (!request.family || request.family == 2)
            {
                if (nic.configured() && nic.config().ipv4)
                {
                    const auto& v4 = *nic.config().ipv4;
                    address(nic.index, v4.prefix, v4.address, 0);
                    bytes[start + 18] = (nic.valid4() == ~u64{0} ? 128 : 0) | (nic.preferred4() <= nic.now() ? 32 : 0);
                    std::array<u8, 16> cache{};
                    L::store(cache, 0, 4, seconds(nic.preferred4()));
                    L::store(cache, 4, 4, seconds(nic.valid4()));
                    attribute(6, cache);
                    attribute(3, ethernet);
                    if (v4.prefix < 31)
                    {
                        auto broadcast = v4.address;
                        for (usize bit = v4.prefix; bit < 32; ++bit)
                        {
                            broadcast[bit / 8] |= 0x80u >> (bit % 8);
                        }
                        attribute(4, broadcast);
                    }
                    finish();
                }
                address(2, 8, net::wire::Ipv4{127, 0, 0, 1}, 254);
                attribute(3, loop);
                finish();
            }
            if (nic.configured() && nic.config().ipv6 && (!request.family || request.family == 10))
            {
                static_assert(net::EthernetInterface::max_ipv6_addresses * 72 + 128 <= 16 * 92 + 20);
                nic.each_ipv6(
                    [&](const auto& v6)
                    {
                        address(
                            nic.index,
                            v6.prefix,
                            v6.address,
                            v6.address[0] == 0xfe && (v6.address[1] & 0xc0) == 0x80 ? 253 : 0
                        );
                        bytes[start + 18] = (v6.temporary ? 1 : 0) | (v6.nodad ? 2 : 0)
                                            | (v6.state == net::Ipv6AddressState::deprecated ? 32 : 0)
                                            | (v6.state == net::Ipv6AddressState::tentative ? 64 : 0)
                                            | (v6.state == net::Ipv6AddressState::duplicated ? 72 : 0)
                                            | (v6.valid_until == ~u64{0} ? 128 : 0);
                        if (v6.no_prefix_route)
                        {
                            std::array<u8, 4> flags{};
                            L::store(flags, 0, 4, bytes[start + 18] | 512);
                            attribute(8, flags);
                        }
                        std::array<u8, 16> cache{};
                        L::store(cache, 0, 4, seconds(v6.preferred_until));
                        L::store(cache, 4, 4, seconds(v6.valid_until));
                        attribute(6, cache);
                        finish();
                    }
                );
            }
        }
        begin(3, request.sequence, 4);
        finish();
    }
};

template <abi::linux_user::Profile P, class Read, class Write>
i64 route_transfer(
    sched::RouteDump& pending,
    net::EthernetInterface& nic,
    sched::FilePages* pool,
    bool sending,
    bool admin,
    u32 port,
    const std::array<u64, 6>& a,
    Read&& read,
    Write&& write
)
{
    using C = abi::linux_user::UdpConstants<P>;
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    using Msg = abi::linux_user::UdpMessage;
    const u32 flags = static_cast<u32>(a[3]);
    if (flags & ~(sending ? C::send_flags_mask() : C::receive_flags_mask()))
    {
        return -95;
    }
    constexpr usize name_size = 12;
    if (sending)
    {
        if (pending.type || pending.queued)
        {
            return -16;
        }
        if (a[2] < 16)
        {
            return -22;
        }
        if (a[2] > sched::FilePages::page_size)
        {
            return -105;
        }
        if (a[4] && a[5])
        {
            std::array<u8, C::sockaddr_input_limit> address{};
            if (a[5] < name_size || a[5] > address.size())
            {
                return -22;
            }
            if (!read(a[4], std::span{address}.first(a[5])))
            {
                return -14;
            }
            if (L::load16(address, 0) != 16)
            {
                return -22;
            }
            if (L::load_int(address, 4) || L::load_int(address, 8))
            {
                return -95;
            }
        }
        if (!pending.buffer)
        {
            pending.pool = pool;
            pending.buffer = sched::acquire_file_page<sched::RouteDump::Buffer>(pool);
            if (!pending.buffer)
            {
                return -105;
            }
        }
        auto input = std::span{*pending.buffer}.last(a[2]);
        if (!read(a[1], input))
        {
            return -14;
        }
        return RouteChangeRequest<P>::send(pending, nic, input.size(), admin, port);
    }
    if (!pending.type && !pending.queued)
    {
        return -11;
    }
    RouteReply<P> reply;
    if (pending.type)
    {
        reply.encode(pending, nic);
    }
    const auto bytes = pending.type ? std::span<const u8>{reply.bytes}.first(reply.size)
                                    : std::span<const u8>{*pending.buffer}.first(pending.queued);
    const usize count = std::min<usize>(a[2], bytes.size());
    if (count && !write(a[1], bytes.first(count)))
    {
        return -14;
    }
    if (a[4])
    {
        std::array<u8, 4> length{};
        if (!read(a[5], length))
        {
            return -14;
        }
        const auto room = L::load_int(length, 0);
        if (room < 0)
        {
            return -22;
        }
        std::array<u8, name_size> name{};
        L::store16(name, 0, 16);
        L::store_int(length, 0, name_size);
        if ((room && !write(a[4], std::span{name}.first(std::min<usize>(room, name_size)))) || !write(a[5], length))
        {
            return -14;
        }
    }
    if (!(flags & *C::message(Msg::peek)))
    {
        pending.type = 0;
        pending.queued = 0;
    }
    return flags & *C::message(Msg::trunc) ? bytes.size() : count;
}

template <abi::linux_user::Profile P>
i64 route_dump(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    bool opening,
    bool sending,
    const std::array<u64, 6>& a
)
{
    using C = abi::linux_user::UdpConstants<P>;
    auto& scheduler = kernel.scheduler();
    auto& resources = process.resources();
    if (opening)
    {
        const u32 type = a[1];
        if (a[2])
        {
            return -93;
        }
        if ((type & C::sock_type_mask) != 3 && (type & C::sock_type_mask) != C::sock_dgram)
        {
            return -94;
        }
        if (type & ~(C::sock_type_mask | C::sock_cloexec | C::sock_nonblock))
        {
            return -22;
        }
        auto reserved = scheduler.reserve_descriptor_slot(resources);
        if (!reserved)
        {
            return -syscall::ErrnoMapper::errno_for(reserved.status());
        }
        const auto fd = reserved.value().fd;
        auto open = scheduler.allocate_description(
            {.readable = true,
             .writable = true,
             .flags = posix::o_RDWR | (type & C::sock_nonblock ? posix::o_NONBLOCK : 0u),
             .route = {.socket = true}}
        );
        if (open)
        {
            auto status =
                scheduler
                    .install_reserved_descriptor(resources, reserved.value(), open.value(), type & C::sock_cloexec);
            if (status)
            {
                return fd;
            }
            scheduler.discard_description(open.value());
            scheduler.cancel_descriptor_slot(resources, reserved.value());
            return -syscall::ErrnoMapper::errno_for(status);
        }
        scheduler.cancel_descriptor_slot(resources, reserved.value());
        return -syscall::ErrnoMapper::errno_for(open.status());
    }
    auto pin = kernel.posix().pin(static_cast<i32>(a[0]));
    if (!pin || !pin->route.socket)
    {
        return -9;
    }
    const net::ServiceScope gate{net::ServiceScope::Access::update};
    return route_transfer<P>(
        pin.get()->route,
        kernel.network_interface(),
        scheduler.file_pages(),
        sending,
        process.credentials().euid == 0,
        process.pid(),
        a,
        [&](u64 address, std::span<u8> bytes)
        { return uaccess::copy_from_user(resources.native_space, bytes.data(), address, bytes.size()); },
        [&](u64 address, std::span<const u8> bytes)
        { return uaccess::copy_to_user(resources.native_space, address, bytes.data(), bytes.size()); }
    );
}
} // namespace ok::user::linux_bootstrap

#pragma once
#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/core/kernel.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::linux_bootstrap
{
// One link dump and one address dump fit in musl's receive buffer independently.
template <abi::linux_user::Profile P>
struct RouteReply
{
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    std::array<u8, 16 * 92 + 20> bytes{};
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
            // IFF_LOWER_UP (0x10000) does not fit SIOCGIFFLAGS; only this dump has it.
            const u32 state = nic.running() ? 0x11043 : nic.up() ? 0x1003 : 0x1002;
            L::store(bytes, start + 24, 4, local ? 0x10049 : state);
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
        };
        const auto seconds = [&](u64 until) -> u32
        {
            return until == ~u64{0} ? ~u32{0} : until <= nic.now() ? 0 : static_cast<u32>((until - nic.now()) / 1000);
        };
        if (request.type == 26)
        {
            if (!request.family || request.family == 10)
            {
                nic.routes6().each(
                    [&](const auto& r)
                    {
                        begin(24, request.sequence, 12);
                        bytes[start + 16] = 10;
                        bytes[start + 17] = r.length;
                        bytes[start + 20] = 254;
                        bytes[start + 21] = r.origin == net::RouteOrigin::router_advertisement ? 9 : 2;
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
                static_assert(net::EthernetInterface::max_ipv6_addresses * 64 + 128 <= 16 * 92 + 20);
                nic.each_ipv6(
                    [&](const auto& v6)
                    {
                        if (v6.state == net::Ipv6AddressState::preferred
                            || v6.state == net::Ipv6AddressState::deprecated)
                        {
                            address(
                                nic.index,
                                v6.prefix,
                                v6.address,
                                v6.address[0] == 0xfe && (v6.address[1] & 0xc0) == 0x80 ? 253 : 0
                            );
                            bytes[start + 18] =
                                (v6.temporary ? 1 : 0) | (v6.state == net::Ipv6AddressState::deprecated ? 32 : 0);
                            std::array<u8, 16> cache{};
                            L::store(cache, 0, 4, seconds(v6.preferred_until));
                            L::store(cache, 4, 4, seconds(v6.valid_until));
                            attribute(6, cache);
                            finish();
                        }
                    }
                );
            }
        }
        begin(3, request.sequence, 4);
        finish();
    }
};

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
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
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
    auto& pending = pin.get()->route;
    if (sending)
    {
        std::array<u8, 17> request{};
        if (a[2] < request.size() || a[2] > 8192)
        {
            return -22;
        }
        if (!uaccess::copy_from_user(resources.native_space, request.data(), a[1], request.size()))
        {
            return -14;
        }
        const auto length = L::load(request, 0, 4);
        const auto type = L::load16(request, 4);
        if (length < request.size() || length > a[2])
        {
            return -22;
        }
        if ((type != 18 && type != 22 && type != 26 && type != 68) || L::load16(request, 6) != 0x301)
        {
            return -95;
        }
        if (pending.type)
        {
            return -16;
        }
        pending.sequence = static_cast<u32>(L::load(request, 8, 4));
        pending.family = request[16];
        pending.type = type;
        return static_cast<i64>(a[2]);
    }
    if (!pending.type)
    {
        return -11;
    }
    RouteReply<P> reply;
    reply.encode(pending, kernel.network_interface());
    const usize count = a[2] < reply.size ? a[2] : reply.size;
    if (count && !uaccess::copy_to_user(resources.native_space, a[1], reply.bytes.data(), count))
    {
        return -14;
    }
    if (!(a[3] & 2))
    {
        pending.type = 0;
    }
    return a[3] & 32 ? reply.size : count;
}
} // namespace ok::user::linux_bootstrap

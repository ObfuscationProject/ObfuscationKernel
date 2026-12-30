#pragma once

#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/net/interface.hpp"

#include <concepts>

namespace ok::user::native
{
// Linux interface ioctls also accept the Unix socket musl uses for
// name lookup. Loopback ("lo", index 2) has read-only queries.
// Ethernet ("eth0", index 1) supports configuration:
//
// - AF_INET6 selects in6_ifreq for address changes and in6_rtmsg for routes.
// - SIOCGIFCONF lists the interface while it has an IPv4 address;
// - SIOCGIFNAME, SIOCGIFINDEX, SIOCGIFFLAGS, SIOCGIFMTU, SIOCGIFHWADDR,
//   SIOCGIFADDR, SIOCGIFNETMASK and SIOCGIFBRDADDR read it (the address
//   queries are EADDRNOTAVAIL without an address);
// - SIOCSIFFLAGS changes IFF_UP only; SIOCSIFADDR assigns the address with its
//   classful prefix (0.0.0.0 removes it) and SIOCSIFNETMASK its prefix, both
//   flushing the IPv4 routes as Linux does (EthernetInterface::set_ipv4);
// - SIOCADDRT and SIOCDELRT add and delete IPv4 routes (an identical route is
//   EEXIST, an off-link gateway ENETUNREACH, a missing route ESRCH).
//
// Changes need `privileged` (euid 0 for Linux CAP_NET_ADMIN): EPERM after the
// request is copied, as Linux orders it. Other names (alias
// labels such as "eth0:1" included) are ENODEV; reject routes and the other
// recognised requests are EOPNOTSUPP. Returns 0 or a negative generic Linux
// errno (linux_bootstrap::complete translates the MIPS numbers).
template <abi::linux_user::Profile Selected, class Read, class Write>
requires requires(Read& read, Write& write, u64 address, std::span<u8> in, std::span<const u8> out) {
    { read(address, in) } -> std::same_as<Status>;
    { write(address, out) } -> std::same_as<Status>;
}
i64 linux_interface_ioctl(
    net::EthernetInterface& nic,
    bool privileged,
    abi::linux_user::InterfaceIoctl operation,
    u64 argument,
    Read&& read,
    Write&& write,
    bool ipv6 = false
)
{
    namespace lu = abi::linux_user;
    using Op = lu::InterfaceIoctl;
    using L = lu::InterfaceIoctlLayout<Selected>;
    constexpr i64 eperm = -1, esrch = -3, enobufs = -105, efault = -14, eexist = -17, enodev = -19, einval = -22,
                  eopnotsupp = -95, eafnosupport = -97, eaddrnotavail = -99, enetdown = -100, enetunreach = -101;
    constexpr auto name = net::EthernetInterface::name;
    const auto named = [&](std::span<const u8> bytes)
    {
        usize size = 0;
        while (size < lu::interface_name_size - 1 && bytes[size])
        {
            ++size;
        }
        if (size != name.size())
        {
            return false;
        }
        for (usize i = 0; i < size; ++i)
        {
            if (bytes[i] != static_cast<u8>(name[i]))
            {
                return false;
            }
        }
        return true;
    };
    const auto put_name = [&](std::span<u8> bytes)
    {
        for (usize i = 0; i < lu::interface_name_size; ++i)
        {
            bytes[i] = i < name.size() ? static_cast<u8>(name[i]) : 0;
        }
    };
    const auto prefix_of = [](const net::wire::Ipv4& mask) -> std::optional<u8>
    {
        // Linux bad_mask: contiguous ones from the top.
        const u32 value = (u32{mask[0]} << 24) | (u32{mask[1]} << 16) | (u32{mask[2]} << 8) | mask[3];
        const u32 host = ~value;
        if (host & (host + 1))
        {
            return std::nullopt;
        }
        u8 length = 0;
        for (u32 bit = 0x80000000U; bit && (value & bit); bit >>= 1)
        {
            ++length;
        }
        return length;
    };
    const auto mask_of = [](u8 prefix)
    {
        const u32 value = prefix ? ~u32{0} << (32 - prefix) : 0;
        return net::wire::Ipv4{
            static_cast<u8>(value >> 24),
            static_cast<u8>(value >> 16),
            static_cast<u8>(value >> 8),
            static_cast<u8>(value)
        };
    };
    const auto route_error = [&](Status status) -> i64
    {
        switch (status.code())
        {
            case StatusCode::ok:
                return 0;
            case StatusCode::already_exists:
                return eexist;
            case StatusCode::not_found:
                return enetunreach;
            case StatusCode::not_initialized:
                return enetdown;
            case StatusCode::no_memory:
                return enobufs;
            default:
                return einval;
        }
    };
    if (ipv6 && (operation == Op::set_address || operation == Op::delete_address))
    {
        std::array<u8, L::in6_ifreq_size> request{};
        if (!read(argument, request))
        {
            return efault;
        }
        if (!privileged)
        {
            return eperm;
        }
        const auto prefix = L::load(request, 16, 4);
        if (prefix > 128)
        {
            return einval;
        }
        if (!nic.configured() || L::load_int(request, 20) != static_cast<i32>(nic.index))
        {
            return enodev;
        }
        const auto ip = L::ipv6(request, 0);
        if (operation == Op::delete_address)
        {
            return nic.remove_ipv6(ip, prefix) ? 0 : eaddrnotavail;
        }
        return route_error(nic.add_ipv6(ip, prefix));
    }
    if (ipv6 && (operation == Op::add_route || operation == Op::delete_route))
    {
        std::array<u8, L::in6_rtmsg_size> request{};
        if (!read(argument, request))
        {
            return efault;
        }
        if (!privileged)
        {
            return eperm;
        }
        const auto length = L::load16(request, 52);
        const auto flags = L::load(request, L::rt6_flags, 4);
        const auto index = L::load_int(request, L::rt6_index);
        const auto metric = static_cast<u32>(L::load(request, 56, 4));
        const auto prefix = L::ipv6(request, 0);
        if (length > 128 || L::load16(request, 54) > 128)
        {
            return einval;
        }
        if (L::load16(request, 54) || (flags & ~u64{lu::rtf_up | lu::rtf_gateway | lu::rtf_host | 0x10000}))
        {
            return eopnotsupp;
        }
        if (!nic.configured() || (index && index != static_cast<i32>(nic.index)))
        {
            return enodev;
        }
        std::optional<net::wire::Ipv6> gateway;
        if (flags & lu::rtf_gateway)
        {
            gateway = L::ipv6(request, 32);
        }
        if (operation == Op::delete_route)
        {
            return nic.remove_route6(prefix, length, gateway, metric ? std::optional<u32>{metric} : std::nullopt)
                       ? 0
                       : esrch;
        }
        if (!index && !gateway)
        {
            return enodev;
        }
        return route_error(nic.add_route6(prefix, length, gateway, metric ? metric : 1024));
    }
    if (operation != Op::probe_lease && static_cast<usize>(operation) >= lu::interface_ioctl_supported)
    {
        return eopnotsupp;
    }

    if (operation == Op::get_config)
    {
        std::array<u8, L::ifconf_size> conf{};
        if (!read(argument, conf))
        {
            return efault;
        }
        const i32 length = L::load_int(conf, 0);
        const u64 buffer = L::load_word(conf, L::ifconf_buffer);
        i32 total = 0;
        for (const auto& a : nic.addresses4())
        {
            if (buffer)
            {
                if (length < total + static_cast<i32>(L::ifreq_size))
                {
                    break;
                }
                std::array<u8, L::ifreq_size> entry{};
                std::copy(a.label.begin(), a.label.end(), entry.begin());
                L::put_ipv4(entry, L::ifreq_union, a.address);
                if (buffer > ~u64{0} - static_cast<u64>(total) || !write(buffer + total, entry))
                {
                    return efault;
                }
            }
            total += L::ifreq_size;
        }
        L::store_int(conf, 0, total);
        return write(argument, conf) ? 0 : efault;
    }

    if (operation == Op::add_route || operation == Op::delete_route)
    {
        std::array<u8, L::rtentry_size> rt{};
        if (!read(argument, rt))
        {
            return efault;
        }
        if (!privileged)
        {
            return eperm;
        }
        const u16 flags = L::load16(rt, L::rt_flags);
        const auto destination = L::ipv4(rt, L::rt_dst);
        u8 length = 32;
        if (!(flags & lu::rtf_host))
        {
            const auto mask = L::ipv4(rt, L::rt_genmask);
            const u16 family = L::family(rt, L::rt_genmask);
            if (family != lu::udp_af_inet && (mask != net::wire::Ipv4{} || family))
            {
                return eafnosupport;
            }
            const auto prefix = prefix_of(mask);
            if (!prefix || net::mask_prefix(destination, *prefix) != destination)
            {
                return einval;
            }
            length = *prefix;
        }
        const i16 metric = static_cast<i16>(L::load16(rt, L::rt_metric));
        if (flags & lu::rtf_reject)
        {
            return eopnotsupp;
        }
        const u64 device = L::load_word(rt, L::rt_dev);
        if (device)
        {
            // rtentry_to_fib_config copies exactly IFNAMSIZ - 1 bytes.
            std::array<u8, lu::interface_name_size> device_name{};
            if (!read(device, std::span{device_name}.first(lu::interface_name_size - 1)))
            {
                return efault;
            }
            if (!named(device_name))
            {
                return enodev;
            }
        }
        if (!nic.configured())
        {
            return enodev;
        }
        std::optional<net::wire::Ipv4> gateway;
        if (L::family(rt, L::rt_gateway) == lu::udp_af_inet && L::ipv4(rt, L::rt_gateway) != net::wire::Ipv4{})
        {
            gateway = L::ipv4(rt, L::rt_gateway);
        }
        const u32 priority = metric > 0 ? static_cast<u32>(metric - 1) : 0;
        if (operation == Op::delete_route)
        {
            const auto removed =
                nic.remove_route4(destination, length, gateway, metric ? std::optional<u32>{priority} : std::nullopt);
            return removed ? 0 : removed.code() == StatusCode::not_found ? esrch : einval;
        }
        if ((flags & lu::rtf_gateway) && !gateway)
        {
            return einval;
        }
        // fib_check_nh_nongw: an on-link route names its device.
        if (!gateway && !device)
        {
            return enodev;
        }
        return route_error(nic.add_route4(destination, length, gateway, priority));
    }

    std::array<u8, L::ifreq_size> request{};
    if (!read(argument, request))
    {
        return efault;
    }
    request[lu::interface_name_size - 1] = 0;
    const std::span<u8> field{request.data() + L::ifreq_union, L::ifreq_size - L::ifreq_union};
    const auto reply = [&]() -> i64 { return write(argument, request) ? 0 : efault; };
    if (operation == Op::get_name && L::load_int(request, L::ifreq_union) == 2)
    {
        for (usize i = 0; i < lu::interface_name_size; ++i)
        {
            request[i] = i == 0 ? 'l' : i == 1 ? 'o' : 0;
        }
        return reply();
    }
    if (request[0] == 'l' && request[1] == 'o' && !request[2])
    {
        if (operation == Op::get_index || operation == Op::get_mtu)
        {
            L::store_int(request, L::ifreq_union, operation == Op::get_index ? 2 : 65536);
            return reply();
        }
        if (operation == Op::get_flags)
        {
            L::store16(request, L::ifreq_union, 0x49);
            return reply();
        }
        if (operation == Op::get_address || operation == Op::get_netmask)
        {
            L::put_ipv4(
                request,
                L::ifreq_union,
                {static_cast<u8>(operation == Op::get_address ? 127 : 255),
                 0,
                 0,
                 static_cast<u8>(operation == Op::get_address)}
            );
            return reply();
        }
    }
    if (operation == Op::get_name)
    {
        if (!nic.configured()
            || L::load_int(request, L::ifreq_union) != static_cast<i32>(net::EthernetInterface::index))
        {
            return enodev;
        }
        put_name(request);
        return reply();
    }
    const bool change = operation == Op::probe_lease || operation == Op::set_flags || operation == Op::set_address
                        || operation == Op::set_netmask;
    if (change && !privileged)
    {
        return eperm;
    }
    if ((operation == Op::probe_lease || operation == Op::set_address || operation == Op::set_netmask)
        && L::family(request, L::ifreq_union) != lu::udp_af_inet)
    {
        return einval;
    }
    const std::string_view label{reinterpret_cast<const char*>(request.data())};
    if (!nic.configured() || !nic.valid_label(label))
    {
        return enodev;
    }
    std::optional<net::wire::Ipv4> address;
    u8 prefix{};
    for (const auto& a : nic.addresses4())
    {
        if (label == name || nic.label_of(a) == label)
        {
            address = a.address;
            prefix = a.prefix;
            break;
        }
    }
    if (label != name && !address && operation != Op::set_address)
    {
        return enodev;
    }
    switch (operation)
    {
        case Op::get_flags:
        {
            u16 flags = lu::iff_broadcast | lu::iff_multicast;
            if (nic.up())
            {
                flags |= lu::iff_up;
            }
            if (nic.running())
            {
                flags |= lu::iff_running;
            }
            for (auto& byte : field)
            {
                byte = 0;
            }
            L::store16(request, L::ifreq_union, flags);
            return reply();
        }
        case Op::set_flags:
            return nic.set_up((L::load16(request, L::ifreq_union) & lu::iff_up) != 0) ? 0 : einval;
        case Op::get_index:
        case Op::get_mtu:
            for (auto& byte : field)
            {
                byte = 0;
            }
            L::store_int(
                request,
                L::ifreq_union,
                operation == Op::get_index ? static_cast<i32>(net::EthernetInterface::index)
                                           : static_cast<i32>(nic.config().mtu)
            );
            return reply();
        case Op::get_hardware_address:
            for (auto& byte : field)
            {
                byte = 0;
            }
            L::store16(request, L::ifreq_union, lu::arphrd_ether);
            for (usize i = 0; i < 6; ++i)
            {
                request[L::ifreq_union + 2 + i] = nic.config().mac[i];
            }
            return reply();
        case Op::get_address:
        case Op::get_netmask:
        case Op::get_broadcast:
        {
            if (!address)
            {
                return eaddrnotavail;
            }
            auto value = *address;
            if (operation == Op::get_netmask)
            {
                value = mask_of(prefix);
            }
            if (operation == Op::get_broadcast)
            {
                // ifa_broadcast: the subnet's all-ones host part below /31, else 0.
                const auto mask = mask_of(prefix);
                for (usize i = 0; i < 4; ++i)
                {
                    value[i] = prefix < 31 ? static_cast<u8>(value[i] | ~mask[i]) : 0;
                }
            }
            L::put_ipv4(request, L::ifreq_union, value);
            return reply();
        }
        case Op::probe_lease:
        {
            using State = net::EthernetInterface::LeaseState;
            const auto state = nic.probe_lease(L::ipv4(request, L::ifreq_union));
            if (state == State::conflict)
            {
                return -98;
            }
            return state == State::available ? 0 : state == State::probing ? -11 : einval;
        }
        case Op::set_address:
        {
            const auto wanted = L::ipv4(request, L::ifreq_union);
            // inet_abc_len: 0.0.0.0 removes the address; class D and E are EINVAL.
            if (wanted == net::wire::Ipv4{})
            {
                return address ? route_error(nic.remove_ipv4(*address, prefix)) : 0;
            }
            if (wanted[0] >= 224)
            {
                return einval;
            }
            if (address && *address == wanted)
            {
                return 0;
            }
            const u8 classful = wanted[0] < 128 ? 8 : wanted[0] < 192 ? 16 : 24;
            return route_error(nic.set_ipv4(wanted, classful, ~u32{0}, ~u32{0}, label));
        }
        case Op::set_netmask:
        {
            if (!address)
            {
                return eaddrnotavail;
            }
            const auto length = prefix_of(L::ipv4(request, L::ifreq_union));
            if (!length)
            {
                return einval;
            }
            return route_error(nic.set_ipv4(*address, *length, ~u32{0}, ~u32{0}, label));
        }
        default:
            return eopnotsupp;
    }
}
} // namespace ok::user::native

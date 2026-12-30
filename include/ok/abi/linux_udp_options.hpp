#pragma once
#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/abi/linux_tcp_data.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/net/native_udp.hpp"

namespace ok::abi::linux_user
{
template <Profile P>
struct UdpIpOptions
{
    using L = InterfaceIoctlLayout<P>;
    using C = UdpConstants<P>;
    using Options = net::NativeUdpOptions;
    static constexpr usize profile = static_cast<usize>(P);

    static bool known(u32 level, u32 option, net::Family family, bool setting)
    {
        const bool v6 = level == 41;
        if ((v6 && family != net::Family::ipv6) || (!v6 && level != 0))
        {
            return false;
        }
        if (setting && option >= 42 && option <= 47)
        {
            return true;
        }
        if (v6)
        {
            return option == 17 || option == 18 || option == 19 || option == 23 || option == 25 || option == 49
                   || option == 51 || (setting ? option == 20 || option == 21 : option == 24);
        }
        return option == 8 || option == 10 || option == 11 || option == 12 || option == 32 || option == 33
               || option == 34
               || (setting ? option == 35 || option == 36 || (option >= 37 && option <= 40) : option == 14);
    }

    static usize input_size(bool v6, u32 option, usize length)
    {
        if (option >= 42 && option <= 47)
        {
            return L::word + (option == 42 || option == 45 ? 128 : 256);
        }
        if (v6)
        {
            return option == 20 || option == 21 ? 20 : 4;
        }
        if (option == 32)
        {
            return length >= 12 ? 12 : length >= 8 ? 8 : 4;
        }
        if (option == 35 || option == 36)
        {
            return length >= 12 ? 12 : 8;
        }
        if (option >= 37 && option <= 40)
        {
            return 12;
        }
        return length >= 4 ? 4 : 1;
    }

    static u32 set(
        net::NativeUdpService& service,
        u32 handle,
        Options options,
        bool v6,
        u32 option,
        std::span<const u8> bytes
    )
    {
        constexpr u32 invalid = 22, device = 19;
        if (!known(v6 ? 41 : 0, option, net::Family::ipv6, true) || bytes.size() < input_size(v6, option, bytes.size()))
        {
            return invalid;
        }
        auto address = [&](usize offset, bool ipv6 = false)
        {
            net::IpAddress ip = ipv6 ? net::IpAddress{net::wire::Ipv6{}} : net::IpAddress{};
            for (usize i = 0; i < (ipv6 ? 16u : 4u); ++i)
            {
                ip.bytes[i] = bytes[offset + i];
            }
            return ip;
        };
        if ((option >= 42 && option <= 47) || (!v6 && option >= 35) || (v6 && (option == 20 || option == 21)))
        {
            using Action = net::Membership;
            Action action = Action::join;
            net::IpAddress group{};
            std::optional<net::IpAddress> source;
            u32 index{};
            if (option >= 42 && option <= 47)
            {
                constexpr Action
                    actions[]{Action::join, Action::block, Action::unblock, Action::leave, Action::join, Action::leave};
                action = actions[option - 42];
                index = L::load(bytes, 0, 4);
                const auto offset = L::word + (v6 ? 8 : 4);
                if (L::load16(bytes, L::word) != (v6 ? 10 : 2))
                {
                    return invalid;
                }
                group = address(offset, v6);
                if (option != 42 && option != 45)
                {
                    if (L::load16(bytes, L::word + 128) != (v6 ? 10 : 2))
                    {
                        return invalid;
                    }
                    source = address(offset + 128, v6);
                }
            }
            else if (v6)
            {
                group = address(0, true);
                index = L::load(bytes, 16, 4);
                if (option == 21)
                {
                    action = Action::leave;
                }
            }
            else
            {
                group = address(0);
                if (option == 36 || option == 40)
                {
                    action = Action::leave;
                }
                if (option == 37)
                {
                    action = Action::unblock;
                }
                if (option == 38)
                {
                    action = Action::block;
                }
                if (option >= 37)
                {
                    source = address(8);
                }
                else if (bytes.size() >= 12)
                {
                    index = L::load(bytes, 8, 4);
                }
                if (!index && !address(4).unspecified()
                    && (!service.interface() || !service.interface()->local(address(4).ipv4())))
                {
                    return device;
                }
            }
            if (index && index != net::EthernetInterface::index)
            {
                return device;
            }
            const auto status = service.membership(handle, action, group, source);
            switch (status.code())
            {
                case StatusCode::ok:
                    return 0;
                case StatusCode::no_device:
                    return device;
                case StatusCode::already_exists:
                    return *C::errno_number(UdpErrno::e_addrinuse);
                case StatusCode::no_space:
                    return *C::errno_number(UdpErrno::e_nobufs);
                case StatusCode::not_found:
                    return *C::errno_number(UdpErrno::e_addrnotavail);
                default:
                    return invalid;
            }
        }
        const i32 n = bytes.size() >= 4 ? L::load_int(bytes, 0) : bytes[0];
        if (!v6 && option == 32)
        {
            const auto requested = address(bytes.size() >= 8 ? 4 : 0);
            auto index = bytes.size() >= 12 ? L::load(bytes, 8, 4) : 0;
            if (index > 1)
            {
                return device;
            }
            if (!requested.unspecified())
            {
                if (!service.interface() || !service.interface()->local(requested.ipv4()))
                {
                    return *C::errno_number(UdpErrno::e_addrnotavail);
                }
                index = 1;
            }
            options.multicast_if = static_cast<u8>(index);
        }
        else if (v6 && option == 17)
        {
            if (n < 0 || n > 1)
            {
                return device;
            }
            options.multicast_if6 = n;
        }
        else if (option == (v6 ? 18u : 33u))
        {
            if (n < -1 || n > 255)
            {
                return invalid;
            }
            (v6 ? options.multicast_hops : options.multicast_ttl) = n < 0 ? 1 : n;
        }
        else if (option == (v6 ? 19u : 34u))
        {
            if (v6 && n != 0 && n != 1)
            {
                return invalid;
            }
            (v6 ? options.multicast_loop6 : options.multicast_loop) = n != 0;
        }
        else if (option == (v6 ? 23u : 10u))
        {
            if (n < 0 || n > 5)
            {
                return invalid;
            }
            (v6 ? options.discover6 : options.discover) = n;
        }
        else if (option == (v6 ? 25u : 11u))
        {
            (v6 ? options.receive_error6 : options.receive_error) = n != 0;
        }
        else if (option == (v6 ? 49u : 8u))
        {
            (v6 ? options.packet_info6 : options.packet_info) = n != 0;
        }
        else if (option == (v6 ? 51u : 12u))
        {
            (v6 ? options.receive_hops : options.receive_ttl) = n != 0;
        }
        else
        {
            return tcp_errno_enoprotoopt[profile];
        }
        return service.set_options(handle, options) ? 0 : invalid;
    }

    static u32 get(
        net::NativeUdpService& service,
        u32 handle,
        const Options& options,
        bool v6,
        u32 option,
        std::span<u8> bytes,
        usize& size
    )
    {
        if (bytes.size() < 4 || size > 4)
        {
            return 22;
        }
        if (!v6 && option == 32)
        {
            if (options.multicast_if && service.interface() && service.interface()->ipv4_address())
            {
                const auto ip = *service.interface()->ipv4_address();
                for (usize i = 0; i < 4; ++i)
                {
                    bytes[i] = ip[i];
                }
            }
            return 0;
        }
        u32 value{};
        if (option == (v6 ? 24u : 14u))
        {
            const auto mtu = service.path_mtu(handle);
            if (!mtu)
            {
                return tcp_errno_enotconn[profile];
            }
            value = mtu.value();
        }
        else if (v6 && option == 17)
        {
            value = options.multicast_if6;
        }
        else if (option == (v6 ? 18u : 33u))
        {
            value = v6 ? options.multicast_hops : options.multicast_ttl;
        }
        else if (option == (v6 ? 19u : 34u))
        {
            value = v6 ? options.multicast_loop6 : options.multicast_loop;
        }
        else if (option == (v6 ? 23u : 10u))
        {
            value = v6 ? options.discover6 : options.discover;
        }
        else if (option == (v6 ? 25u : 11u))
        {
            value = v6 ? options.receive_error6 : options.receive_error;
        }
        else if (option == (v6 ? 49u : 8u))
        {
            value = v6 ? options.packet_info6 : options.packet_info;
        }
        else if (option == (v6 ? 51u : 12u))
        {
            value = v6 ? options.receive_hops : options.receive_ttl;
        }
        else
        {
            return tcp_errno_enoprotoopt[profile];
        }
        if (size && size < 4 && !v6 && value <= 255)
        {
            bytes[0] = value;
            size = 1;
        }
        else
        {
            L::store(bytes, 0, 4, value);
        }
        return 0;
    }
};
} // namespace ok::abi::linux_user

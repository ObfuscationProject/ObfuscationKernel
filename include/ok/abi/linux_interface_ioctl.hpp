#pragma once

// Linux interface and routing ioctls on a socket: the request numbers of
// include/uapi/linux/sockios.h (no architecture overrides them), the flags of
// linux/if.h and linux/route.h, and the per-profile layouts of struct ifreq,
// struct ifconf and struct rtentry (musl 1.2.5 net/if.h and net/route.h, the
// same sizes and offsets as the kernel's). Values only; no user memory or
// interface authority. tests/host/linux_interface_ioctl_tests.cpp checks them
// against musl on all ten profiles.
#include "ok/abi/linux_udp_data.hpp"
#include "ok/abi/linux_user.hpp"
#include "ok/net/ip.hpp"

#include <optional>
#include <span>

namespace ok::abi::linux_user
{
enum class InterfaceIoctl : u8
{
    add_route,
    delete_route,
    get_name,
    get_config,
    get_flags,
    set_flags,
    get_address,
    set_address,
    get_broadcast,
    get_netmask,
    set_netmask,
    get_mtu,
    get_hardware_address,
    get_index,
    // Linux implements these; the kernel refuses them with EOPNOTSUPP.
    get_destination,
    set_destination,
    set_broadcast,
    get_metric,
    set_metric,
    set_mtu,
    set_hardware_address,
    delete_address, // SIOCDIFADDR on AF_INET6 only
    count,
    probe_lease
};
inline constexpr usize interface_ioctl_supported = static_cast<usize>(InterfaceIoctl::get_destination);
// SIOCADDRT, SIOCDELRT, SIOCGIFNAME, SIOCGIFCONF, SIOCGIFFLAGS, SIOCSIFFLAGS,
// SIOCGIFADDR, SIOCSIFADDR, SIOCGIFBRDADDR, SIOCGIFNETMASK, SIOCSIFNETMASK,
// SIOCGIFMTU, SIOCGIFHWADDR, SIOCGIFINDEX; then SIOCGIFDSTADDR,
// SIOCSIFDSTADDR, SIOCSIFBRDADDR, SIOCGIFMETRIC, SIOCSIFMETRIC, SIOCSIFMTU,
// SIOCSIFHWADDR, SIOCDIFADDR.
inline constexpr std::array<u32, static_cast<usize>(InterfaceIoctl::count)> interface_ioctl_numbers{
    0x890bU, 0x890cU, 0x8910U, 0x8912U, 0x8913U, 0x8914U, 0x8915U, 0x8916U, 0x8919U, 0x891bU, 0x891cU,
    0x8921U, 0x8927U, 0x8933U, 0x8917U, 0x8918U, 0x891aU, 0x891dU, 0x891eU, 0x8922U, 0x8924U, 0x8936U
};
inline constexpr usize interface_name_size = 16; // IFNAMSIZ
inline constexpr u16 iff_up = 0x1U, iff_broadcast = 0x2U, iff_running = 0x40U, iff_multicast = 0x1000U;
inline constexpr u16 rtf_up = 0x1U, rtf_gateway = 0x2U, rtf_host = 0x4U, rtf_reject = 0x200U;
inline constexpr u16 arphrd_ether = 1U;

// The request is the low 32 bits of the argument word (Linux `unsigned int cmd`).
[[nodiscard]] constexpr std::optional<InterfaceIoctl> interface_ioctl(u64 request)
{
    const u32 value = static_cast<u32>(request);
    if (value == 0x89f0)
    {
        return InterfaceIoctl::probe_lease;
    }
    for (usize i = 0; i < interface_ioctl_numbers.size(); ++i)
    {
        if (interface_ioctl_numbers[i] == value)
        {
            return static_cast<InterfaceIoctl>(i);
        }
    }
    return std::nullopt;
}

template <Profile Selected>
requires SupportedProfile<Selected>
struct InterfaceIoctlLayout final
{
    static constexpr usize word = Codec<Selected>::profile.word_bytes;
    static constexpr bool big_endian = Codec<Selected>::profile.big_endian;
    // in6_ifreq has two 32-bit scalars after the address. in6_rtmsg
    // aligns its unsigned long after the metric at offset 56.
    static constexpr usize in6_ifreq_size = 24, in6_rtmsg_size = word == 8 ? 80 : 72;
    static constexpr usize rt6_flags = word == 8 ? 72 : 64, rt6_index = rt6_flags + 4;

    [[nodiscard]] static constexpr net::wire::Ipv6 ipv6(std::span<const u8> bytes, usize at)
    {
        net::wire::Ipv6 result{};
        for (usize i = 0; i < result.size(); ++i)
        {
            result[i] = bytes[at + i];
        }
        return result;
    }

    // struct ifreq: the name, then a union of a sockaddr, short flags, int
    // index/MTU and struct ifmap (two unsigned longs, a short, three chars).
    static constexpr usize ifreq_size = interface_name_size + (word == 8 ? 24 : 16);
    static constexpr usize ifreq_union = interface_name_size;
    // struct ifconf: int ifc_len, then the buffer pointer (word aligned).
    static constexpr usize ifconf_size = 2 * word, ifconf_buffer = word;
    // struct rtentry: unsigned long rt_pad1, three struct sockaddr, unsigned
    // short rt_flags, short rt_pad2, unsigned long rt_pad3, a pointer-sized
    // pad, short rt_metric, char *rt_dev, two unsigned longs and a short.
    static constexpr usize rtentry_size = word == 8 ? 120 : 84;
    static constexpr usize rt_dst = word, rt_gateway = word + 16, rt_genmask = word + 32, rt_flags = word + 48;
    static constexpr usize rt_metric = word == 8 ? 80 : 64, rt_dev = word == 8 ? 88 : 68;

    [[nodiscard]] static constexpr u16 load16(std::span<const u8> bytes, usize at)
    {
        return big_endian ? static_cast<u16>((u16{bytes[at]} << 8) | bytes[at + 1])
                          : static_cast<u16>((u16{bytes[at + 1]} << 8) | bytes[at]);
    }

    static constexpr void store16(std::span<u8> bytes, usize at, u16 value)
    {
        bytes[at + (big_endian ? 0 : 1)] = static_cast<u8>(value >> 8);
        bytes[at + (big_endian ? 1 : 0)] = static_cast<u8>(value);
    }

    [[nodiscard]] static constexpr u64 load(std::span<const u8> bytes, usize at, usize width)
    {
        u64 value{};
        for (usize i = 0; i < width; ++i)
        {
            value |= u64{bytes[at + i]} << (8 * (big_endian ? width - 1 - i : i));
        }
        return value;
    }

    static constexpr void store(std::span<u8> bytes, usize at, usize width, u64 value)
    {
        for (usize i = 0; i < width; ++i)
        {
            bytes[at + i] = static_cast<u8>(value >> (8 * (big_endian ? width - 1 - i : i)));
        }
    }

    [[nodiscard]] static constexpr i32 load_int(std::span<const u8> bytes, usize at)
    {
        return static_cast<i32>(static_cast<u32>(load(bytes, at, 4)));
    }

    static constexpr void store_int(std::span<u8> bytes, usize at, i32 value)
    {
        store(bytes, at, 4, static_cast<u32>(value));
    }

    [[nodiscard]] static constexpr u64 load_word(std::span<const u8> bytes, usize at)
    {
        return load(bytes, at, word);
    }

    // A struct sockaddr slot holding a sockaddr_in: family in host order,
    // port, address, zero padding.
    [[nodiscard]] static constexpr u16 family(std::span<const u8> bytes, usize at)
    {
        return load16(bytes, at);
    }

    [[nodiscard]] static constexpr net::wire::Ipv4 ipv4(std::span<const u8> bytes, usize at)
    {
        return {bytes[at + 4], bytes[at + 5], bytes[at + 6], bytes[at + 7]};
    }

    static constexpr void put_ipv4(std::span<u8> bytes, usize at, const net::wire::Ipv4& address)
    {
        for (usize i = 0; i < 16; ++i)
        {
            bytes[at + i] = 0;
        }
        store16(bytes, at, static_cast<u16>(udp_af_inet));
        for (usize i = 0; i < 4; ++i)
        {
            bytes[at + 4 + i] = address[i];
        }
    }
};
} // namespace ok::abi::linux_user

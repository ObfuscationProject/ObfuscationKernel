#pragma once

#include <ok/net/ip.hpp>

namespace ok::net
{
enum class Family : u8
{
    ipv4 = 4,
    ipv6 = 6
};

// A transport endpoint address of either family. IPv4 keeps its octets in
// bytes[0..4) and zeros elsewhere, so a default value is 0.0.0.0. Translation
// between mapped names and IPv4 happens at the socket boundary.
struct IpAddress
{
    Family family{Family::ipv4};
    std::array<u8, 16> bytes{};

    constexpr IpAddress() = default;

    constexpr IpAddress(const wire::Ipv4& address)
    {
        for (usize i = 0; i < 4; ++i)
        {
            bytes[i] = address[i];
        }
    }

    constexpr IpAddress(const wire::Ipv6& address)
        : family{Family::ipv6}
        , bytes{address}
    {
    }

    constexpr IpAddress(u8 a, u8 b, u8 c, u8 d)
        : bytes{a, b, c, d}
    {
    }

    [[nodiscard]] constexpr bool v4() const
    {
        return family == Family::ipv4;
    }

    [[nodiscard]] constexpr bool v6() const
    {
        return family == Family::ipv6;
    }

    [[nodiscard]] constexpr wire::Ipv4 ipv4() const
    {
        return {bytes[0], bytes[1], bytes[2], bytes[3]};
    }

    [[nodiscard]] constexpr wire::Ipv6 ipv6() const
    {
        return bytes;
    }

    [[nodiscard]] constexpr u8 operator[](usize index) const
    {
        return bytes[index];
    }

    [[nodiscard]] constexpr bool loopback() const
    {
        return v4() ? wire::loopback(ipv4()) : wire::loopback(ipv6());
    }

    // Only a destination names this host. A wildcard bind stays a wildcard.
    [[nodiscard]] constexpr IpAddress destination() const
    {
        if (!unspecified())
        {
            return *this;
        }
        if (v4())
        {
            return {127, 0, 0, 1};
        }
        wire::Ipv6 one{};
        one[15] = 1;
        return one;
    }

    [[nodiscard]] constexpr bool unspecified() const
    {
        return v4() ? wire::unspecified(ipv4()) : wire::unspecified(ipv6());
    }

    [[nodiscard]] constexpr bool multicast() const
    {
        return v4() ? wire::multicast(ipv4()) : wire::multicast(ipv6());
    }

    [[nodiscard]] constexpr IpAddress unmapped() const
    {
        if (v6() && wire::ipv4_mapped(bytes))
        {
            return {bytes[12], bytes[13], bytes[14], bytes[15]};
        }
        return *this;
    }

    [[nodiscard]] constexpr IpAddress named(Family domain) const
    {
        if (domain == Family::ipv6 && v4())
        {
            return wire::Ipv6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255, bytes[0], bytes[1], bytes[2], bytes[3]};
        }
        return *this;
    }

    [[nodiscard]] constexpr bool covers(const IpAddress& other, bool dual) const
    {
        return overlaps(other) || (dual && v6() && other.v4() && unspecified());
    }

    [[nodiscard]] constexpr bool overlaps(const IpAddress& other) const
    {
        return family == other.family && (*this == other || unspecified() || other.unspecified());
    }

    // A unicast address a transport may use as either end of a connection.
    [[nodiscard]] constexpr bool unicast() const
    {
        if (v4())
        {
            return bytes[0] && bytes[0] < 224;
        }
        const auto a = ipv6();
        return !wire::unspecified(a) && !wire::multicast(a) && !wire::ipv4_mapped(a);
    }

    [[nodiscard]] constexpr bool operator==(const IpAddress&) const = default;

    [[nodiscard]] constexpr bool operator==(const wire::Ipv4& address) const
    {
        return v4() && ipv4() == address;
    }

    [[nodiscard]] constexpr bool operator==(const wire::Ipv6& address) const
    {
        return v6() && bytes == address;
    }
};
} // namespace ok::net

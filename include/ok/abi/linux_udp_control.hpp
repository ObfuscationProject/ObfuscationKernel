#pragma once
#include "ok/abi/linux_udp_options.hpp"

namespace ok::abi::linux_user
{
template <Profile P>
struct UdpControl
{
    using M = UnixMessageCodec<P>;
    using L = InterfaceIoctlLayout<P>;
    static constexpr usize header = M::cmsg_header_bytes;

    static constexpr usize aligned(usize n)
    {
        return (n + M::word_bytes - 1) & ~(M::word_bytes - 1);
    }

    static constexpr usize capacity = 128;

    static u32 parse(
        std::span<const u8> input,
        net::IpAddress destination,
        const net::NativeUdpService& service,
        net::IpAddress& source,
        int& hops
    )
    {
        constexpr u32 invalid = 22;
        bool info = false, ttl = false;
        const bool mapped = destination.v6() && destination.unmapped().v4();
        destination = destination.unmapped();
        const bool v6 = destination.v6();
        if (input.size() > capacity || input.size() < header)
        {
            return invalid;
        }
        while (!input.empty())
        {
            if (input.size() < header)
            {
                return invalid;
            }
            const u64 length = M::load(input.first(M::word_bytes));
            if (length < header || length > input.size())
            {
                return invalid;
            }
            const auto level = L::load(input, header - 8, 4), type = L::load(input, header - 4, 4);
            const auto data = input.subspan(header, static_cast<usize>(length) - header);
            // An IPv6 socket names its IPv4 source in the IPv6 record too, as packet() reports it.
            const bool named = v6 || (mapped && level == 41 && type == 50);
            if (level != (named ? 41u : 0u))
            {
                return invalid;
            }
            if (type == (named ? 50u : 8u))
            {
                if (info || data.size() != (named ? 20u : 12u))
                {
                    return invalid;
                }
                info = true;
                const auto index = L::load(data, named ? 16 : 0, 4);
                if (index && index != (destination.loopback() ? 2u : 1u))
                {
                    return 19;
                }
                source = named ? net::IpAddress{net::wire::Ipv6{}} : net::IpAddress{};
                for (usize i = 0; i < (named ? 16u : 4u); ++i)
                {
                    source.bytes[i] = data[(named ? 0 : 4) + i];
                }
                source = source.unmapped();
                if (source.v6() != v6)
                {
                    return invalid;
                }
                if (!source.unspecified()
                    && (!service.local_address(source) || source.loopback() != destination.loopback()))
                {
                    return *UdpConstants<P>::errno_number(UdpErrno::e_addrnotavail);
                }
            }
            else if (type == (v6 ? 52u : 2u))
            {
                if (ttl || data.size() != 4)
                {
                    return invalid;
                }
                ttl = true;
                hops = L::load_int(data, 0);
                if (hops > 255 || hops < (v6 ? -1 : 1))
                {
                    return invalid;
                }
            }
            else
            {
                return invalid;
            }
            if (aligned(length) >= input.size())
            {
                break;
            }
            input = input.subspan(aligned(length));
        }
        return 0;
    }

    std::array<u8, capacity> bytes{};
    usize used{};
    bool truncated{};

    void append(usize limit, u32 level, u32 type, std::span<const u8> data)
    {
        const usize length = header + data.size();
        const usize available = used >= limit ? 0 : std::min(limit, bytes.size()) - used;
        if (available < length)
        {
            truncated = true;
        }
        if (available < header)
        {
            return;
        }
        auto out = std::span{bytes}.subspan(used);
        M::store(out.first(M::word_bytes), std::min(length, available));
        L::store(out, header - 8, 4, level);
        L::store(out, header - 4, 4, type);
        for (usize i = 0; i < data.size() && header + i < available; ++i)
        {
            out[header + i] = data[i];
        }
        used += std::min(aligned(length), available);
    }

    static u32 number(const net::UdpError& e)
    {
        constexpr auto p = static_cast<usize>(P);
        using K = net::wire::IcmpErrorKind;
        switch (e.error.kind)
        {
            case K::mtu:
                return *UdpConstants<P>::errno_number(UdpErrno::e_msgsize);
            case K::host_unreachable:
                return tcp_errno_ehostunreach[p];
            case K::network_unreachable:
                return tcp_errno_enetunreach[p];
            case K::refused:
                return e.peer.v4() && e.code == 2 ? tcp_errno_enoprotoopt[p] : tcp_errno_econnrefused[p];
            case K::prohibited:
                return 13;
            case K::protocol:
                return tcp_errno_eproto[p];
            default:
                return 5;
        }
    }

    void error(usize limit, const net::UdpError& e)
    {
        std::array<u8, 44> data{};
        const bool v6 = e.peer.v6();
        L::store(data, 0, 4, number(e));
        data[4] = v6 ? 3 : 2;
        data[5] = e.type;
        data[6] = e.code;
        L::store(data, 8, 4, e.error.mtu);
        if (!e.offender.unspecified())
        {
            const auto name = encode_socket_name<P>(e.offender, 0);
            if (name)
            {
                for (usize i = 0; i < name.value().size; ++i)
                {
                    data[16 + i] = name.value().bytes[i];
                }
            }
        }
        append(limit, v6 ? 41 : 0, v6 ? 25 : 11, std::span{data}.first(v6 ? 44 : 32));
    }

    void packet(
        usize limit,
        const net::NativeUdpOptions& options,
        const net::EthernetInterface* nic,
        net::IpAddress destination,
        u8 hops
    )
    {
        const bool v6 = destination.v6();
        const u32 index = destination.loopback() ? 2 : 1;
        std::array<u8, 20> data{};
        if (!v6 && options.packet_info)
        {
            L::store(data, 0, 4, index);
            auto local = destination.ipv4();
            if (index == 1 && nic && !nic->local(local))
            {
                if (auto source = nic->source(local); source)
                {
                    local = source.value();
                }
            }
            for (usize i = 0; i < 4; ++i)
            {
                data[4 + i] = local[i];
                data[8 + i] = destination[i];
            }
            append(limit, 0, 8, std::span{data}.first(12));
        }
        if (options.packet_info6)
        {
            const auto named = destination.named(net::Family::ipv6);
            for (usize i = 0; i < 16; ++i)
            {
                data[i] = named[i];
            }
            L::store(data, 16, 4, index);
            append(limit, 41, 50, data);
        }
        if (v6 ? options.receive_hops : options.receive_ttl)
        {
            L::store(data, 0, 4, hops);
            append(limit, v6 ? 41 : 0, v6 ? 52 : 2, std::span{data}.first(4));
        }
    }
};
} // namespace ok::abi::linux_user

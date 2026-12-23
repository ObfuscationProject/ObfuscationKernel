#include <ok/net/icmp.hpp>

// Isolated freestanding object checks, not packet delivery or native execution.
ok::Result<ok::usize> compile_net_core_reply(std::span<std::byte> output, ok::net::wire::Bytes packet)
{
    using namespace ok::net::wire;
    if (ip_version(packet) == 6)
    {
        auto ip = ipv6(packet);
        if (!ip)
        {
            return ip.status();
        }
        auto message = icmp<Ipv6Family>(ip.value());
        if (!message)
        {
            return message.status();
        }
        if (message.value().type != icmpv6::echo_request)
        {
            auto nd = neighbor_discovery(ip.value(), message.value());
            if (!nd)
            {
                return nd.status();
            }
            return build_neighbor_advertisement(
                output,
                nd.value().target,
                ip.value().source,
                nd.value().target,
                false,
                true,
                true,
                nd.value().source_link
            );
        }
        return build_icmp<Ipv6Family>(
            output,
            ip.value().destination,
            ip.value().source,
            64,
            0,
            icmpv6::echo_reply,
            0,
            message.value().rest,
            message.value().body
        );
    }
    auto ip = ipv4(packet);
    if (!ip)
    {
        return ip.status();
    }
    if (ip.value().protocol == protocol_udp)
    {
        auto datagram = udp<Ipv4Family>(ip.value());
        if (!datagram)
        {
            return datagram.status();
        }
        return build_icmp_error<Ipv4Family>(
            output,
            ip.value().destination,
            ip.value().source,
            1,
            icmpv4::unreachable,
            icmpv4::port_unreachable,
            0,
            packet
        );
    }
    auto message = icmp<Ipv4Family>(ip.value());
    if (!message)
    {
        return message.status();
    }
    return build_icmp<Ipv4Family>(
        output,
        ip.value().destination,
        ip.value().source,
        64,
        0,
        icmpv4::echo_reply,
        0,
        message.value().rest,
        message.value().body
    );
}

#include <ok/net/neighbour.hpp>
#include <ok/net/route.hpp>

ok::Result<ok::net::wire::Mac> compile_net_core_next_hop(
    ok::net::NeighbourCache<ok::net::wire::Ipv6>& cache,
    const ok::net::RouteTable<ok::net::wire::Ipv6>& routes,
    const ok::net::wire::Ipv6& destination,
    ok::u64 now
)
{
    auto route = routes.lookup(destination, now);
    if (!route)
    {
        return route.status();
    }
    return cache.resolve(route.value().next_hop, now);
}

ok::usize compile_net_core_neighbour_tick(ok::net::NeighbourCache<ok::net::wire::Ipv4>& cache, ok::u64 now)
{
    std::array<ok::net::Solicitation<ok::net::wire::Ipv4>, 4> out{};
    auto due = cache.tick(now, out);
    return due ? due.value() : 0;
}

#include <ok/net/interface.hpp>

ok::usize compile_net_core_interface(ok::net::EthernetInterface& nic, ok::net::wire::Bytes frame, ok::u64 now)
{
    auto received = nic.receive(frame, now);
    if (received.family == ok::net::Delivery::ipv4 || received.family == ok::net::Delivery::ipv6)
    {
        nic.unreachable(received);
    }
    static_cast<void>(nic.tick(now));
    return nic.flush([](ok::net::wire::Bytes) { return true; }) + nic.control_pending();
}

#include <ok/net/tcp_transport.hpp>

ok::usize compile_net_core_tcp(
    ok::net::tcp::Connection<>& connection,
    ok::net::wire::Bytes packet,
    std::span<std::byte> output,
    ok::u64 now
)
{
    static_cast<void>(connection.receive(packet, now));
    auto prepared = connection.prepare(output, now);
    if (!prepared || !prepared.value())
    {
        return 0;
    }
    static_cast<void>(connection.complete_transmit(prepared.value()->token, true, now));
    return prepared.value()->length + connection.snapshot().congestion_window;
}

#include <ok/net/probe.hpp>

void compile_net_core_probe(
    ok::net::LinkProbe& probe,
    ok::net::EthernetInterface& nic,
    ok::net::NativeTcpStreamService& service,
    ok::u64 now
)
{
    struct Iss
    {
        ok::Result<ok::u32> operator()(ok::net::tcp::Endpoint, ok::net::tcp::Endpoint)
        {
            return ok::u32{1};
        }
    } iss;

    probe.step(nic, service, now, iss, [](std::string_view) {});
}

#include <ok/user/linux_interface_ioctl.hpp>

// The interface ioctls over the profile's own layout (not executed).
ok::i64 compile_net_core_interface_ioctl(
    ok::net::EthernetInterface& nic,
    ok::u64 request,
    ok::u64 argument,
    std::span<ok::u8> memory
)
{
    namespace lu = ok::abi::linux_user;
#if defined(OK_ARCH_TARGET_I386)
    constexpr auto profile = lu::Profile::i386;
#elif defined(OK_ARCH_TARGET_AARCH64)
    constexpr auto profile = lu::Profile::aarch64;
#elif defined(OK_ARCH_TARGET_ARM32)
    constexpr auto profile = lu::Profile::arm32;
#elif defined(OK_ARCH_TARGET_RV64)
    constexpr auto profile = lu::Profile::rv64;
#elif defined(OK_ARCH_TARGET_RV32)
    constexpr auto profile = lu::Profile::rv32;
#elif defined(OK_ARCH_TARGET_LOONGARCH64)
    constexpr auto profile = lu::Profile::loongarch64;
#elif defined(OK_ARCH_TARGET_MIPS)
    constexpr auto profile = lu::Profile::mips;
#elif defined(OK_ARCH_TARGET_MIPS64)
    constexpr auto profile = lu::Profile::mips64;
#elif defined(OK_ARCH_TARGET_PPC)
    constexpr auto profile = lu::Profile::ppc;
#else
    constexpr auto profile = lu::Profile::x86_64;
#endif
    const auto operation = lu::interface_ioctl(request);
    if (!operation)
    {
        return -25;
    }
    const auto in = [&](ok::u64 address, std::span<ok::u8> out) -> ok::Status
    {
        if (address > memory.size() || out.size() > memory.size() - address)
        {
            return ok::Status::fault();
        }
        for (ok::usize i = 0; i < out.size(); ++i)
        {
            out[i] = memory[address + i];
        }
        return {};
    };
    const auto out = [&](ok::u64 address, std::span<const ok::u8> bytes) -> ok::Status
    {
        if (address > memory.size() || bytes.size() > memory.size() - address)
        {
            return ok::Status::fault();
        }
        for (ok::usize i = 0; i < bytes.size(); ++i)
        {
            memory[address + i] = bytes[i];
        }
        return {};
    };
    return ok::user::native::linux_interface_ioctl<profile>(nic, true, *operation, argument, in, out);
}

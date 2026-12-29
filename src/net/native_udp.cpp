#include "ok/net/native_udp.hpp"

#include "ok/arch/bytes.hpp"

namespace ok::net
{
namespace
{
bool zero(wire::Mac address)
{
    for (u8 byte : address)
    {
        if (byte)
        {
            return false;
        }
    }
    return true;
}

bool zero(wire::Ipv4 address)
{
    for (u8 byte : address)
    {
        if (byte)
        {
            return false;
        }
    }
    return true;
}

IpAddress unspecified(Family family)
{
    return family == Family::ipv6 ? IpAddress{wire::Ipv6{}} : IpAddress{};
}

bool broadcast(wire::Mac address)
{
    for (u8 byte : address)
    {
        if (byte != 0xff)
        {
            return false;
        }
    }
    return true;
}

bool overlap(wire::Bytes input, std::span<std::byte> output, usize written)
{
    if (input.empty() || !written)
    {
        return false;
    }
    const auto first = reinterpret_cast<uptr>(input.data());
    const auto second = reinterpret_cast<uptr>(output.data());
    return first >= second ? first - second < written : second - first < input.size();
}

void put_mac(std::span<std::byte> output, usize offset, wire::Mac address)
{
    for (usize i = 0; i < address.size(); ++i)
    {
        output[offset + i] = std::byte{address[i]};
    }
}

void put_ip(std::span<std::byte> output, usize offset, wire::Ipv4 address)
{
    for (usize i = 0; i < address.size(); ++i)
    {
        output[offset + i] = std::byte{address[i]};
    }
}
} // namespace

Status NativeUdpService::attach_interface(EthernetInterface& interface)
{
    if (configured_ || interface_)
    {
        return Status::busy("UDP interface must attach before configuration");
    }
    interface_ = &interface;
    return Status::success();
}

bool NativeUdpService::reachable(const IpAddress& destination) const
{
    if (destination.loopback())
    {
        return true;
    }
    if (!configured_)
    {
        return false;
    }
    if (!interface_)
    {
        return destination == link_.peer_ip;
    }
    if (destination.multicast())
    {
        return interface_->up() && (destination.v4() || interface_->config().ipv6);
    }
    return destination.v4() ? interface_->routable(destination.ipv4()) : interface_->routable(destination.ipv6());
}

NativeUdpRoute NativeUdpService::route(const IpAddress& destination) const
{
    if (destination.loopback())
    {
        return NativeUdpRoute::unicast;
    }
    if (configured_ && interface_ && destination.v4() && interface_->broadcast(destination.ipv4()))
    {
        return NativeUdpRoute::broadcast;
    }
    return reachable(destination) ? NativeUdpRoute::unicast : NativeUdpRoute::unreachable;
}

bool NativeUdpService::local_address(const IpAddress& address) const
{
    if (address.loopback())
    {
        return true;
    }
    if (!configured_)
    {
        return false;
    }
    if (!interface_)
    {
        return address == link_.local_ip;
    }
    return address.v4() ? interface_->local(address.ipv4()) : interface_->local(address.ipv6());
}

Status NativeUdpService::configure(NativeUdpLink link)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    if (configured_)
    {
        return Status::already_exists("UDP link is already configured");
    }
    if (zero(link.local_mac) || zero(link.peer_mac) || (link.local_mac[0] & 1) || (link.peer_mac[0] & 1)
        || link.local_mac == link.peer_mac || zero(link.local_ip) || zero(link.peer_ip)
        || link.local_ip == link.peer_ip)
    {
        return Status::invalid_argument("static UDP link requires distinct unicast identities");
    }
    if (interface_ && !interface_->configured())
    {
        const InterfaceConfig
            config{link.local_mac, 1500, Ipv4Configuration{link.local_ip, 24, link.peer_ip, link.peer_mac}, true};
        if (auto status = interface_->configure(config); !status)
        {
            return status;
        }
    }
    link_ = link;
    configured_ = true;
    return Status::success();
}

Status NativeUdpService::configure(const InterfaceConfig& config)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    if (configured_)
    {
        return Status::already_exists("UDP link is already configured");
    }
    if (!interface_)
    {
        return Status::not_initialized("UDP interface configuration needs an attached interface");
    }
    if (!interface_->configured())
    {
        if (auto status = interface_->configure(config); !status)
        {
            return status;
        }
    }
    link_ = {};
    link_.local_mac = config.mac;
    if (config.ipv4)
    {
        link_.local_ip = config.ipv4->address;
    }
    configured_ = true;
    return Status::success();
}

NativeUdpService::Socket* NativeUdpService::find(u32 handle)
{
    const u32 index = handle & 0xffu;
    if (!index || index > sockets_.size())
    {
        return nullptr;
    }
    auto& socket = sockets_[index - 1];
    return socket.used && socket.generation == (handle >> 8) ? &socket : nullptr;
}

const NativeUdpService::Socket* NativeUdpService::find(u32 handle) const
{
    return const_cast<NativeUdpService*>(this)->find(handle);
}

Result<u32> NativeUdpService::open(Family family, u32 uid)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    if (family == Family::ipv6 && !interface_)
    {
        return Status::unsupported("IPv6 UDP needs the network interface");
    }
    for (usize i = 0; i < sockets_.size(); ++i)
    {
        auto& socket = sockets_[i];
        if (socket.used || socket.retired)
        {
            continue;
        }
        if (socket.generation == 0x00ffffffu)
        {
            socket.retired = true;
            continue;
        }
        const u32 generation = socket.generation + 1;
        socket = {};
        // An unused socket guarantees room for one more distinct UID.
        for (usize n = 0; n < owners_.size(); ++n)
        {
            if (!owners_[n].sockets)
            {
                socket.owner = n;
            }
            else if (owners_[n].uid == uid)
            {
                socket.owner = n;
                break;
            }
        }
        auto& owner = owners_[socket.owner];
        owner.uid = uid;
        ++owner.sockets;
        socket.used = true;
        socket.family = family;
        socket.bound_address = socket.address = socket.peer_address = unspecified(family);
        socket.generation = generation;
        return (generation << 8) | static_cast<u32>(i + 1);
    }
    return Status::no_memory("bounded UDP socket table is full");
}

Result<Family> NativeUdpService::family(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return socket->family;
}

Status NativeUdpService::close(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    const u32 generation = socket->generation;
    while (socket->count)
    {
        dequeue(*socket);
    }
    if (interface_)
    {
        interface_->multicast().close(u32{1} << (socket - sockets_.data()), interface_->now());
    }
    if (socket->cached)
    {
        free_[returned_++] = socket->queue[socket->head];
    }
    if (socket->moves)
    {
        static_cast<void>(readiness_sequence_.advance(socket->moves));
    }
    --owners_[socket->owner].sockets;
    set_port(*socket, 0);
    *socket = {};
    socket->generation = generation;
    mark_changed(*socket);
    return Status::success();
}

bool NativeUdpService::local_writable(const IpAddress& address) const
{
    return address.loopback() || (!configured_ && interface_);
}

Status NativeUdpService::select_address(Socket& socket, const IpAddress& address)
{
    if (local_writable(socket.address) != local_writable(address))
    {
        mark_changed(socket);
        if (!advance_readiness())
        {
            return status();
        }
    }
    socket.address = address;
    return {};
}

void NativeUdpService::set_port(Socket& socket, u16 port)
{
    if (socket.port == port)
    {
        return;
    }
    const auto bit = u32{1} << (&socket - sockets_.data());
    if (socket.bound)
    {
        auto& bucket = ports_[socket.port % ports_.size()];
        bucket &= ~bit;
        // Compact ranks on removal so slot reuse cannot reverse bind order.
        for (u32 mask = bucket; mask; mask &= mask - 1)
        {
            auto& other = sockets_[lowest_bit(mask)];
            if (other.port == socket.port && other.bind_order > socket.bind_order)
            {
                --other.bind_order;
            }
        }
    }
    socket.port = port;
    socket.bound = port != 0;
    if (port)
    {
        auto& bucket = ports_[port % ports_.size()];
        socket.bind_order = 0;
        for (u32 mask = bucket; mask; mask &= mask - 1)
        {
            socket.bind_order += sockets_[lowest_bit(mask)].port == port;
        }
        bucket |= bit;
    }
}

bool NativeUdpService::port_used(const IpAddress& address, u16 port, const Socket* joining, bool automatic) const
{
    for (u32 mask = ports_[port % ports_.size()]; mask; mask &= mask - 1)
    {
        const auto& socket = sockets_[lowest_bit(mask)];
        if (socket.used && socket.bound && socket.port == port
            && (socket.bound_address.covers(address, !socket.options.v6_only)
                || address.covers(socket.bound_address, !joining->options.v6_only))
            && !(
                !automatic
                && ((joining->options.reuse_port && socket.options.reuse_port && joining->owner == socket.owner)
                    || (joining->options.reuse_address && socket.options.reuse_address
                        && !(joining->options.reuse_port && socket.options.reuse_port)))
            ))
        {
            return true;
        }
    }
    return false;
}

Result<u16> NativeUdpService::ephemeral_port(const Socket& socket, const IpAddress& address)
{
    // There are at most sixteen sockets, so seventeen consecutive candidates
    // guarantee a free port without scanning the entire ephemeral range.
    for (usize attempt = 0; attempt <= socket_capacity; ++attempt)
    {
        const u16 port = next_ephemeral_;
        next_ephemeral_ = port == 65535 ? 49152 : static_cast<u16>(port + 1);
        if (!port_used(address, port, &socket, true))
        {
            return port;
        }
    }
    return Status::no_space("no ephemeral UDP port in the bounded probe window");
}

Status NativeUdpService::bind(u32 handle, IpAddress address, u16 port)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (socket->family == Family::ipv6 && !socket->options.v6_only)
    {
        address = address.unmapped();
    }
    if (address.family != socket->family && (socket->options.v6_only || socket->family != Family::ipv6))
    {
        return Status::invalid_argument("UDP address family differs from the socket");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_ && !address.loopback())
    {
        return Status::not_initialized("UDP link is not configured");
    }
    if (!port || (!local_address(address) && !address.unspecified() && !address.multicast()))
    {
        return Status::invalid_argument("unsupported local UDP address or port");
    }
    if (socket->bound || port_used(address, port, socket))
    {
        return Status::already_exists("UDP port is already bound");
    }
    if (auto state = select_address(*socket, address); !state)
    {
        return state;
    }
    socket->bound_address = address;
    set_port(*socket, port);
    socket->port_locked = true;
    return Status::success();
}

Status NativeUdpService::bind_ephemeral(u32 handle, IpAddress address)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (socket->family == Family::ipv6 && !socket->options.v6_only)
    {
        address = address.unmapped();
    }
    if (address.family != socket->family && (socket->options.v6_only || socket->family != Family::ipv6))
    {
        return Status::invalid_argument("UDP address family differs from the socket");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_ && !address.loopback())
    {
        return Status::not_initialized("UDP link is not configured");
    }
    if (!local_address(address) && !address.unspecified() && !address.multicast())
    {
        return Status::invalid_argument("unsupported local UDP address");
    }
    if (socket->bound)
    {
        return Status::already_exists("UDP endpoint is already bound");
    }
    const auto port = ephemeral_port(*socket, address);
    if (!port)
    {
        return port.status();
    }
    if (auto state = select_address(*socket, address); !state)
    {
        return state;
    }
    socket->bound_address = address;
    set_port(*socket, port.value());
    return Status::success();
}

Status NativeUdpService::autobind(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_)
    {
        return Status::not_initialized("UDP link is not configured");
    }
    if (socket->bound)
    {
        return Status::success();
    }
    const auto port = ephemeral_port(*socket, socket->bound_address);
    if (!port)
    {
        return port.status();
    }
    set_port(*socket, port.value());
    return Status::success();
}

Status NativeUdpService::connect(u32 handle, IpAddress address, u16 port)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (socket->family == Family::ipv6 && !socket->options.v6_only)
    {
        address = address.unmapped();
    }
    if (address.family != socket->family && (socket->options.v6_only || socket->family != Family::ipv6))
    {
        return Status::invalid_argument("UDP address family differs from the socket");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_ && !address.loopback())
    {
        return Status::not_initialized("UDP link is not configured");
    }
    const auto path = route(address);
    if (path == NativeUdpRoute::unreachable)
    {
        return Status::invalid_argument("UDP peer has no route");
    }
    if (path == NativeUdpRoute::broadcast && !socket->options.broadcast)
    {
        return Status::denied("UDP broadcast peer needs the broadcast option");
    }
    if (socket->options.bound_device && socket->options.loop_device != address.loopback())
    {
        return Status::not_found("UDP destination outside bound device");
    }
    auto source =
        local_source(socket->bound_address.multicast() ? unspecified(address.family) : socket->bound_address, address);
    if (!source)
    {
        return source.status();
    }
    u16 local_port = socket->port;
    if (!socket->bound)
    {
        auto available = ephemeral_port(*socket, socket->bound_address);
        if (!available)
        {
            return available.status();
        }
        local_port = available.value();
    }
    if (auto state = select_address(*socket, source.value()); !state)
    {
        return state;
    }
    set_port(*socket, local_port);
    socket->peer_address = address;
    socket->peer_port = port;
    socket->associated = true;
    return Status::success();
}

Result<bool> NativeUdpService::shutdown(u32 handle, u32 how)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (how > 2)
    {
        return Status::invalid_argument("invalid UDP shutdown direction");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    // Linux sets the bits even when the caller gets ENOTCONN.
    if (!advance_readiness())
    {
        return status();
    }
    socket->read_shutdown |= how != 1;
    socket->write_shutdown |= how != 0;
    mark_changed(*socket);
    return socket->associated;
}

Status NativeUdpService::disconnect(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_ && !socket->address.loopback())
    {
        return Status::not_initialized("UDP link is not configured");
    }
    if (auto state = select_address(*socket, socket->bound_address); !state)
    {
        return state;
    }
    socket->associated = false;
    socket->peer_address = unspecified(socket->family);
    socket->peer_port = 0;
    if (!socket->port_locked)
    {
        set_port(*socket, 0);
    }
    return Status::success();
}

Result<IpAddress> NativeUdpService::local_source(const IpAddress& address, const IpAddress& destination) const
{
    if (destination.loopback())
    {
        if (address.unspecified())
        {
            return unspecified(destination.family).destination();
        }
        if (!address.loopback() || address.family != destination.family)
        {
            return Status::invalid_argument("UDP loopback source required");
        }
        return address;
    }
    if (address.loopback())
    {
        return Status::invalid_argument("UDP loopback source cannot leave the host");
    }
    if (!interface_)
    {
        return IpAddress{link_.local_ip};
    }
    if (!address.unspecified() && address.family != destination.family)
    {
        return Status::invalid_argument("UDP source family mismatch");
    }
    if (destination.v4())
    {
        if (!address.unspecified())
        {
            if (!interface_->local(address.ipv4()))
            {
                return Status::invalid_argument("UDP socket address is no longer an interface address");
            }
            return address;
        }
        const auto current = interface_->source(destination.ipv4());
        return IpAddress{current ? current.value() : wire::Ipv4{}};
    }
    if (!address.unspecified())
    {
        if (!interface_->local(address.ipv6()))
        {
            return Status::invalid_argument("IPv6 source expired");
        }
        return address;
    }
    auto source = interface_->source(destination.ipv6());
    if (!source)
    {
        return source.status();
    }
    return IpAddress{source.value()};
}

u16 NativeUdpService::limit(const Socket& socket, const IpAddress& address) const
{
    if (!interface_ || address.loopback())
    {
        return 1500;
    }
    const auto mtu = address.v4() ? interface_->config().mtu : interface_->ipv6_mtu();
    const auto mode = address.v4() ? socket.options.discover : socket.options.discover6;
    if (socket.mtu && mode && mode < 3 && socket.path_until > interface_->now() && socket.path == address)
    {
        return std::min(mtu, socket.mtu);
    }
    return mtu;
}

Result<u16> NativeUdpService::path_mtu(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket || !socket->associated)
    {
        return Status::invalid_argument("UDP socket is not connected");
    }
    return limit(*socket, socket->peer_address);
}

Result<usize> NativeUdpService::build_datagram(
    u32 handle,
    IpAddress destination,
    u16 port,
    wire::Bytes payload,
    std::span<std::byte> frame,
    IpAddress requested_source
)
{
    return build(handle, destination, port, payload, frame, requested_source, false);
}

Result<usize> NativeUdpService::Transfer::send(
    u32 handle,
    IpAddress destination,
    u16 port,
    usize size,
    std::span<std::byte> frame,
    IpAddress source,
    int hops
)
{
    auto staging = send_buffer(handle, destination, size);
    if (size > staging.size())
    {
        return Status::message_size("UDP transfer exceeds the slot");
    }
    return service_
        .build(handle, destination, port, staging.first(size), frame, source, owns_ && size <= datagram_capacity, hops);
}

Result<usize> NativeUdpService::build(
    u32 handle,
    IpAddress destination,
    u16 port,
    wire::Bytes payload,
    std::span<std::byte> frame,
    IpAddress requested_source,
    bool staged,
    int hops
)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ && !interface_ && !destination.loopback())
    {
        return Status::not_initialized("UDP link is not configured");
    }
    if (socket->family == Family::ipv6 && !socket->options.v6_only)
    {
        destination = destination.unmapped();
    }
    if (destination.family != socket->family && (socket->options.v6_only || socket->family != Family::ipv6))
    {
        return Status::invalid_argument("UDP address family differs from the socket");
    }
    if (socket->options.bound_device && socket->options.loop_device != destination.loopback())
    {
        return Status::not_found("UDP destination outside bound device");
    }
    const auto path = route(destination);
    if (path == NativeUdpRoute::unreachable)
    {
        return Status::invalid_argument("UDP destination has no route");
    }
    if (path == NativeUdpRoute::broadcast && !socket->options.broadcast)
    {
        return Status::denied("UDP broadcast needs the broadcast option");
    }
    // sock_alloc_send_pskb reports a pending error before sending.
    if (auto pending = pending_error(*socket); !pending)
    {
        return pending;
    }
    if (socket->write_shutdown)
    {
        return Status::broken_pipe("UDP send side is shut down");
    }
    const bool v6 = destination.v6();
    const usize header = v6 ? 48 : 28;
    if (payload.size() > fragmented_capacity || (v6 && payload.size() > 1452))
    {
        return Status::message_size("UDP datagram exceeds the slot");
    }
    if (payload.size() > datagram_capacity)
    {
        if (!large_send(socket->options, destination))
        {
            return Status::message_size("large IPv4 datagram requires fragmentation");
        }
        frame = assembly_;
    }
    const usize packet_size = header + payload.size();
    const auto mtu = limit(*socket, destination);
    const auto mode = socket->options.discover;
    const bool df = mode == 2 || mode == 3 || (mode == 1 && packet_size <= mtu);
    if ((v6 || df) && packet_size > mtu)
    {
        return Status::message_size("UDP packet exceeds path MTU");
    }
    const bool multicast = destination.multicast();
    if (hops < 0)
    {
        hops = multicast ? (v6 ? socket->options.multicast_hops : socket->options.multicast_ttl) : 64;
    }
    if (hops > 255 || (!hops && !multicast))
    {
        return Status::invalid_argument("invalid UDP hop limit");
    }
    const usize frame_size = 14 + packet_size > 60 ? 14 + packet_size : 60;
    if (!destination.loopback() && frame.size() < frame_size)
    {
        return Status::overflow("UDP frame output capacity is too small");
    }
    if (!destination.loopback() && overlap(payload, frame, frame_size))
    {
        return Status::invalid_argument("UDP payload aliases the frame output");
    }
    u16 source_port = socket->port;
    if (!socket->bound)
    {
        auto available = ephemeral_port(*socket, socket->bound_address);
        if (!available)
        {
            return available.status();
        }
        source_port = available.value();
    }
    const auto from = socket->address.multicast() ? unspecified(destination.family) : socket->address;
    auto source = local_source(requested_source.unspecified() ? from : requested_source, destination);
    if (!source)
    {
        return source.status();
    }
    if (destination.loopback())
    {
        if (!socket->bound)
        {
            set_port(*socket, source_port);
        }
        auto result =
            queue(source.value(), destination, {source_port, port, true, payload}, staged, static_cast<u8>(hops));
        if (!result)
        {
            return result.status();
        }
        if (result.value().kind == NativeUdpFrameKind::unbound)
        {
            socket->last_peer = destination;
            socket->last_source = source.value();
            socket->last_port = port;
            auto refused = icmp_error(
                source.value(),
                source_port,
                destination,
                port,
                {wire::IcmpErrorKind::refused, true},
                destination,
                3,
                3,
                payload
            );
            if (!refused)
            {
                return refused.status();
            }
        }
        return usize{0};
    }
    const auto built = v6 ? wire::build_udp<wire::Ipv6Family>(
                                frame.subspan(14, packet_size),
                                source.value().ipv6(),
                                destination.ipv6(),
                                source_port,
                                port,
                                0,
                                static_cast<u8>(hops ? hops : 1),
                                payload
                            )
                          : wire::build_udp(
                                frame.subspan(14, packet_size),
                                source.value().ipv4(),
                                destination.ipv4(),
                                source_port,
                                port,
                                next_identifier_,
                                static_cast<u8>(hops ? hops : 1),
                                payload
                            );
    if (!built)
    {
        return built.status();
    }
    // An implicit binding keeps the wildcard address (Linux autobind), so
    // broadcast replies and a later address still reach the socket. The
    // static peer profile reports its exact source until disconnect.
    if (!socket->bound)
    {
        if (!v6 && !interface_)
        {
            socket->address = link_.local_ip;
        }
        set_port(*socket, source_port);
    }
    if (!v6)
    {
        ++next_identifier_;
    }
    if (interface_)
    {
        if (!socket->associated)
        {
            socket->last_peer = destination;
            socket->last_source = source.value();
            socket->last_port = port;
        }
        if (multicast)
        {
            if (v6 ? socket->options.multicast_loop6 : socket->options.multicast_loop)
            {
                auto delivered = queue(
                    source.value(),
                    destination,
                    {source_port, port, true, payload},
                    false,
                    static_cast<u8>(hops)
                );
                if (!delivered)
                {
                    return delivered.status();
                }
            }
            if (!hops)
            {
                return usize{0};
            }
        }
        auto packet = frame.subspan(14, packet_size);
        if (!v6 && !df)
        {
            wire::be16(packet, 6, 0);
            wire::be16(packet, 10, 0);
            wire::be16(packet, 10, wire::checksum(packet.first(20)));
            if (packet_size > mtu)
            {
                return interface_->fragment(packet, mtu);
            }
        }
        return interface_->output(frame, packet_size);
    }
    put_mac(frame, 0, link_.peer_mac);
    put_mac(frame, 6, link_.local_mac);
    wire::be16(frame, 12, 0x0800);
#ifdef OK_NET_POINT
    OK_NET_POINT(cleared, frame_size - 14 - packet_size);
#endif
    bulk::fill(frame.data() + 14 + packet_size, 0, frame_size - 14 - packet_size);
    return frame_size;
}

NativeUdpFrame NativeUdpService::drop()
{
    if (dropped_frames_ != ~u64{0})
    {
        ++dropped_frames_;
    }
    return {};
}

Result<NativeUdpFrame> NativeUdpService::ingest(wire::Bytes frame, std::span<std::byte> reply)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_)
    {
        return Status::not_initialized("UDP link is not configured");
    }
    const auto ethernet = wire::ethernet(frame);
    if (!ethernet || ethernet.value().source != link_.peer_mac)
    {
        return drop();
    }
    if (ethernet.value().type == 0x0806)
    {
        if (ethernet.value().destination != link_.local_mac && !broadcast(ethernet.value().destination))
        {
            return drop();
        }
        const auto arp = wire::arp(ethernet.value().payload);
        if (!arp || arp.value().operation != 1 || arp.value().sender_mac != link_.peer_mac
            || arp.value().sender_ip != link_.peer_ip || arp.value().target_ip != link_.local_ip
            || (!zero(arp.value().target_mac) && arp.value().target_mac != link_.local_mac))
        {
            return drop();
        }
        if (reply.size() < 60)
        {
            return Status::overflow("ARP reply frame capacity is too small");
        }
        for (usize i = 0; i < 60; ++i)
        {
            reply[i] = std::byte{};
        }
        put_mac(reply, 0, link_.peer_mac);
        put_mac(reply, 6, link_.local_mac);
        wire::be16(reply, 12, 0x0806);
        wire::be16(reply, 14, 1);
        wire::be16(reply, 16, 0x0800);
        reply[18] = std::byte{6};
        reply[19] = std::byte{4};
        wire::be16(reply, 20, 2);
        put_mac(reply, 22, link_.local_mac);
        put_ip(reply, 28, link_.local_ip);
        put_mac(reply, 32, link_.peer_mac);
        put_ip(reply, 38, link_.peer_ip);
        return NativeUdpFrame{NativeUdpFrameKind::arp_reply, 60};
    }
    if (ethernet.value().type != 0x0800 || ethernet.value().destination != link_.local_mac)
    {
        return drop();
    }
    const auto ip = wire::ipv4(ethernet.value().payload);
    if (!ip || ip.value().source != link_.peer_ip || ip.value().destination != link_.local_ip || !ip.value().ttl)
    {
        return drop();
    }
    const auto udp = wire::udp(ip.value());
    if (!udp || !udp.value().checksum_present || udp.value().payload.size() > datagram_capacity
        || wire::be16(ip.value().payload, 4) != ip.value().payload.size())
    {
        return drop();
    }
    auto queued = queue(ip.value().source, ip.value().destination, udp.value(), false, ip.value().ttl);
    if (queued && queued.value().kind == NativeUdpFrameKind::unbound)
    {
        return drop();
    }
    return queued;
}

Result<NativeUdpFrame> NativeUdpService::deliver(wire::Bytes packet)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    if (!configured_ || !interface_)
    {
        return Status::not_initialized("UDP interface is not configured");
    }
    if (wire::ip_version(packet) == 6)
    {
        const auto ip = wire::ipv6(packet);
        return ip ? deliver_ip<wire::Ipv6Family>(ip.value()) : drop();
    }
    const auto ip = wire::ipv4(packet);
    return ip ? deliver_ip<wire::Ipv4Family>(ip.value()) : drop();
}

bool NativeUdpService::matches(
    const Socket& socket,
    const IpAddress& source,
    const IpAddress& destination,
    const wire::Udp& udp
)
{
    return !(
        !socket.used || !socket.bound || socket.port != udp.destination_port
        || (socket.options.bound_device && socket.options.loop_device != destination.loopback())
        || !socket.address.covers(destination, !socket.options.v6_only)
        || (socket.associated
            && (socket.peer_address != source || (socket.peer_port && socket.peer_port != udp.source_port)))
    );
}

usize NativeUdpService::recipient(const IpAddress& source, const IpAddress& destination, const wire::Udp& udp) const
{
    std::array<u8, socket_capacity> candidates;
    usize count{};
    unsigned specificity = 0;
    for (u32 mask = ports_[udp.destination_port % ports_.size()]; mask; mask &= mask - 1)
    {
#ifdef OK_NET_POINT
        OK_NET_POINT(scans, 1);
#endif
        const auto index = lowest_bit(mask);
        const auto& socket = sockets_[index];
        if (!matches(socket, source, destination, udp))
        {
            continue;
        }
        const unsigned score = 16 * socket.associated + 8 * (socket.peer_port != 0) + 4 * !socket.address.unspecified()
                               + 2 * socket.options.bound_device + (socket.family == destination.family);
        if (score > specificity)
        {
            count = 0;
            specificity = score;
        }
        if (score == specificity)
        {
            candidates[count++] = static_cast<u8>(index);
        }
    }
    if (!count)
    {
        return socket_capacity;
    }
    usize best = candidates[0];
    for (usize i = 1; i < count; ++i)
    {
        if (sockets_[candidates[i]].bind_order > sockets_[best].bind_order)
        {
            best = candidates[i];
        }
    }
    // SO_REUSEADDR alone delivers to the newest equally specific bind.
    const auto& winner = sockets_[best];
    if (count > 1 && winner.options.reuse_port && !winner.associated)
    {
        usize group{};
        for (usize i = 0; i < count; ++i)
        {
            const auto& member = sockets_[candidates[i]];
            if (member.options.reuse_port && member.owner == winner.owner)
            {
                candidates[group++] = candidates[i];
            }
        }
        // Keep a peer on one receiver while the eligible group is unchanged.
        u32 hash = 2166136261u;
        for (const auto byte : source.bytes)
        {
            hash = (hash ^ byte) * 16777619u;
        }
        hash = (hash ^ udp.source_port) * 16777619u;
        best = candidates[(hash ^ (hash >> 16)) % group];
    }
    return best;
}

Result<NativeUdpFrame> NativeUdpService::queue(
    const IpAddress& source,
    const IpAddress& destination,
    const wire::Udp& udp,
    bool staged,
    u8 hops
)
{
    const bool multicast = destination.multicast();
    // Every socket on a shared port hears a broadcast.
    if (!multicast && !(destination.v4() && interface_ && interface_->broadcast(destination.ipv4())))
    {
        const auto best = recipient(source, destination, udp);
        if (best == socket_capacity)
        {
            return NativeUdpFrame{NativeUdpFrameKind::unbound};
        }
        return enqueue(best, source, destination, udp, staged, hops);
    }
    NativeUdpFrame delivered{NativeUdpFrameKind::unbound};
    const u32 receivers = !multicast   ? ~u32{0}
                          : interface_ ? interface_->multicast().receivers(destination, source)
                                       : 0;
    for (u32 mask = receivers & ports_[udp.destination_port % ports_.size()]; mask; mask &= mask - 1)
    {
#ifdef OK_NET_POINT
        OK_NET_POINT(scans, 1);
#endif
        const auto index = lowest_bit(mask);
        const auto& socket = sockets_[index];
        if (matches(socket, source, destination, udp))
        {
            auto result = enqueue(index, source, destination, udp, false, hops);
            if (!result)
            {
                return result.status();
            }
            if (result.value().kind == NativeUdpFrameKind::udp_queued)
            {
                delivered = result.value();
            }
        }
    }
    return delivered;
}

Result<NativeUdpFrame> NativeUdpService::enqueue(
    usize best,
    const IpAddress& source,
    const IpAddress& destination,
    const wire::Udp& udp,
    bool staged,
    u8 hops
)
{
    auto& socket = sockets_[best];
    usize large = 0;
    if (udp.payload.size() > datagram_capacity)
    {
        while (large < large_.size() && occupied_[large])
        {
            ++large;
        }
        if (large == large_.size() || udp.payload.size() > fragmented_capacity)
        {
            return drop();
        }
    }
    const bool shared = socket.count >= queue_capacity;
    auto& owner = owners_[socket.owner];
    if (socket.count == burst_capacity || (shared && (extra_ == shared_slots || owner.extra == user_slots)))
    {
        return drop();
    }
    if (!advance_readiness())
    {
        return status();
    }
    if (shared)
    {
        ++owner.extra;
        ++extra_;
    }
    auto index = std::exchange(socket.cached, false) ? socket.queue[socket.head]
                 : returned_                         ? free_[--returned_]
                                                     : static_cast<u8>(next_++);
    if (staged)
    {
        std::swap(index, spare_);
    }
    socket.queue[(socket.head + socket.count) % burst_capacity] = index;
    auto& queued = messages_[index];
    queued.source = source;
    queued.destination = destination;
    queued.source_port = udp.source_port;
    queued.hops = hops;
    queued.size = udp.payload.size();
    if (queued.size > datagram_capacity)
    {
        queued.large = static_cast<u8>(large);
        occupied_[large] = true;
        bulk::copy(large_[large].data(), udp.payload.data(), queued.size);
    }
    else if (!staged)
    {
        bulk::copy(queued.bytes.data(), udp.payload.data(), queued.size);
    }
    ++socket.count;
    mark_changed(socket);
    return NativeUdpFrame{NativeUdpFrameKind::udp_queued, 0, (socket.generation << 8) | static_cast<u32>(best + 1)};
}

Result<bool> NativeUdpService::icmp_error(
    const IpAddress& local,
    u16 local_port,
    const IpAddress& peer,
    u16 peer_port,
    wire::IcmpErrorClass error,
    IpAddress offender,
    u8 type,
    u8 code,
    wire::Bytes quoted
)
{
    if (auto state = status(); !state)
    {
        return state;
    }
    for (auto& socket : sockets_)
    {
        if (!socket.used || !socket.bound || socket.port != local_port
            || !socket.address.covers(local, !socket.options.v6_only))
        {
            continue;
        }
        if (socket.associated
                ? socket.peer_address != peer || socket.peer_port != peer_port
                : socket.last_peer != peer || socket.last_source != local || socket.last_port != peer_port)
        {
            continue;
        }
        const bool extended = peer.v4() ? socket.options.receive_error : socket.options.receive_error6;
        const bool refusal =
            (socket.associated || extended) && error.hard && error.kind == wire::IcmpErrorKind::refused;
        bool learned = false;
        if (interface_ && error.kind == wire::IcmpErrorKind::mtu && error.mtu && error.mtu < limit(socket, peer))
        {
            const u32 floor = peer.v4() ? 576 : 1280;
            socket.mtu = static_cast<u16>(std::max(floor, error.mtu));
            socket.path = peer;
            socket.path_until = std::min(interface_->now(), ~u64{0} - 600000) + 600000;
            learned = true;
        }
        if (!refusal && !extended)
        {
            return learned;
        }
        if (!advance_readiness())
        {
            return status();
        }
        if (extended)
        {
            if (socket.error_count == socket.errors.size())
            {
                socket.error_head = (socket.error_head + 1) % socket.errors.size();
                --socket.error_count;
            }
            auto& e = socket.errors[(socket.error_head + socket.error_count++) % socket.errors.size()];
            e = {peer, offender, peer_port, error, type, code};
            e.quoted = static_cast<u8>(std::min(quoted.size(), e.payload.size()));
            if (e.quoted)
            {
                bulk::copy(e.payload.data(), quoted.data(), e.quoted);
            }
        }
        socket.refused |= refusal;
        mark_changed(socket);
        return true;
    }
    return false;
}

Result<UdpError> NativeUdpService::pop_error(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (!socket->error_count)
    {
        return Status::would_block("empty UDP error queue");
    }
    auto result = socket->errors[socket->error_head];
    --socket->error_count;
    socket->error_head = (socket->error_head + 1) % socket->errors.size();
    if (result.error.kind == wire::IcmpErrorKind::refused)
    {
        socket->refused = false;
    }
    mark_changed(*socket);
    return result;
}

Status NativeUdpService::take_error(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return pending_error(*socket);
}

Status NativeUdpService::pending_error(Socket& socket)
{
    if (!std::exchange(socket.refused, false))
    {
        return Status::success();
    }
    return Status::connection_refused("UDP peer refused an earlier datagram");
}

u64 NativeUdpService::sequence() const
{
    auto value = readiness_sequence_.value();
    for (const auto& socket : sockets_)
    {
        value += socket.moves;
    }
    return value;
}

bool NativeUdpService::advance_readiness()
{
    if (readiness_sequence_.remaining() <= u64{~u32{}} * socket_capacity)
    {
        for (auto& socket : sockets_)
        {
            if (socket.moves)
            {
                static_cast<void>(readiness_sequence_.advance(std::exchange(socket.moves, 0)));
            }
        }
    }
    return readiness_sequence_.advance();
}

Result<NativeUdpReadiness> NativeUdpService::readiness(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return NativeUdpReadiness{
        socket->count,
        sequence(),
        readiness_sequence_.terminal(),
        socket->refused,
        local_writable(socket->address),
        socket->error_count != 0,
        socket->read_shutdown,
        socket->write_shutdown
    };
}

Result<NativeUdpBindingSnapshot> NativeUdpService::binding(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return NativeUdpBindingSnapshot{socket->bound, socket->address.named(socket->family), socket->port};
}

Result<NativeUdpPeerSnapshot> NativeUdpService::peer(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return NativeUdpPeerSnapshot{socket->associated, socket->peer_address.named(socket->family), socket->peer_port};
}

Result<NativeUdpOptions> NativeUdpService::options(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return socket->options;
}

Status NativeUdpService::membership(u32 handle, Membership action, IpAddress group, std::optional<IpAddress> source)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor();
    }
    if (!interface_ || !configured_ || socket->options.loop_device || (group.v6() && !interface_->config().ipv6))
    {
        return Status::no_device();
    }
    if (group.family != socket->family && (socket->family != Family::ipv6 || socket->options.v6_only))
    {
        return Status::invalid_argument();
    }
    return interface_->multicast()
        .update(u32{1} << (socket - sockets_.data()), action, group, source, interface_->now());
}

Status NativeUdpService::set_options(u32 handle, NativeUdpOptions options)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (socket->bound
        && (socket->options.reuse_port != options.reuse_port || socket->options.v6_only != options.v6_only))
    {
        return Status::invalid_argument("UDP reuse group is fixed at bind");
    }
    if (!options.receive_error && !options.receive_error6)
    {
        socket->error_count = socket->error_head = 0;
    }
    socket->options = options;
    return Status::success();
}

Result<NativeUdpDatagram> NativeUdpService::peek(u32 handle) const
{
    const auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    return front(*socket);
}

Result<NativeUdpDatagram> NativeUdpService::front(const Socket& socket) const
{
    if (!socket.count)
    {
        return status().ok() ? Status::would_block("UDP receive queue is empty") : status();
    }
    const auto& message = messages_[socket.queue[socket.head]];
    return NativeUdpDatagram{
        message.source.named(socket.family),
        message.source_port,
        {message.size > datagram_capacity ? large_[message.large].data() : message.bytes.data(), message.size},
        message.destination,
        message.hops
    };
}

Result<NativeUdpDatagram> NativeUdpService::receive_front(u32 handle)
{
    return receive_front(find(handle));
}

Result<NativeUdpDatagram> NativeUdpService::receive_front(Socket* socket)
{
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (auto error = pending_error(*socket); !error)
    {
        return error;
    }
    return front(*socket);
}

Result<NativeUdpDatagram> NativeUdpService::Transfer::receive(u32 handle, bool peek)
{
    auto* socket = service_.find(handle);
    auto result = service_.receive_front(socket);
    if (!result)
    {
        return result;
    }
    if (result.value().payload.size() > datagram_capacity)
    {
        if (!owns_)
        {
            return Status::busy("large UDP receive scratch is in use");
        }
        auto& payload = result.value().payload;
        bulk::copy(service_.oversized_.data(), payload.data(), payload.size());
        payload = {service_.oversized_.data(), payload.size()};
    }
    else if (peek || !owns_)
    {
        // A copy callback may itself consume a peeked packet.
        auto& payload = result.value().payload;
        bulk::copy(fallback_.data(), payload.data(), payload.size());
        payload = {fallback_.data(), payload.size()};
    }
    else
    {
        std::swap(service_.spare_, socket->queue[socket->head]);
    }
    if (!peek)
    {
        static_cast<void>(service_.advance_readiness());
        service_.dequeue(*socket);
    }
    return result;
}

Status NativeUdpService::consume(u32 handle)
{
    auto* socket = find(handle);
    if (!socket)
    {
        return Status::bad_descriptor("stale UDP socket handle");
    }
    if (!socket->count)
    {
        return status().ok() ? Status::would_block("UDP receive queue is empty") : status();
    }
    // Exhaustion retires admission, but consuming retained data must succeed.
    static_cast<void>(advance_readiness());
    dequeue(*socket);
    return Status::success();
}

void NativeUdpService::dequeue(Socket& socket)
{
    if (socket.count > queue_capacity)
    {
        --owners_[socket.owner].extra;
        --extra_;
    }
    const auto& message = messages_[socket.queue[socket.head]];
    if (message.size > datagram_capacity)
    {
        occupied_[message.large] = false;
    }
    free_[returned_++] = socket.queue[socket.head];
    socket.head = (socket.head + 1) % burst_capacity;
    --socket.count;
}

usize NativeUdpService::active_sockets() const
{
    usize count = 0;
    for (const auto& socket : sockets_)
    {
        if (socket.used)
        {
            ++count;
        }
    }
    return count;
}
} // namespace ok::net

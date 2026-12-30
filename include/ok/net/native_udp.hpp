#pragma once

#include "ok/core/lowest_bit.hpp"
#include "ok/net/address.hpp"
#include "ok/net/interface.hpp"
#include "ok/net/native_udp_readiness_sequence.hpp"
#include "ok/net/wire.hpp"

#include <array>
#include <span>
#include <utility>

namespace ok::sched
{
class ProcObserver;
} // namespace ok::sched

namespace ok::net
{

// Serialized boot-CPU diagnostic profile. The driver owns complete frame
// buffers; this service owns datagrams and never retains borrowed frame bytes.
struct NativeUdpLink
{
    wire::Mac local_mac{}, peer_mac{};
    wire::Ipv4 local_ip{}, peer_ip{};
};

// `unbound`: a valid datagram no socket accepts (the caller may answer with
// ICMP port unreachable).
enum class NativeUdpFrameKind : u8
{
    dropped,
    arp_reply,
    udp_queued,
    unbound
};

struct NativeUdpFrame
{
    NativeUdpFrameKind kind{NativeUdpFrameKind::dropped};
    usize reply_length{};
    // Exact generation-tagged endpoint, only after a datagram is queued.
    u32 queued_handle{};
};

struct NativeUdpReadiness
{
    usize queued_datagrams{};
    u64 sequence{};
    bool terminal{};
    // An ICMP error is pending; the next receive or send reports it.
    bool error{};
    bool local_writable{};
    // Errors wait in the queue of IP_RECVERR: news for poll, never the end of a receive.
    bool queued_error{};
    bool read_shutdown{}, write_shutdown{};

    [[nodiscard]] bool readable() const
    {
        return queued_datagrams != 0;
    }

    [[nodiscard]] bool may_wait(u64 observed) const
    {
        return !readable() && !read_shutdown && !error && !terminal && sequence == observed;
    }
};

// Copied diagnostic state only; callers retain endpoint lifetime separately.
struct NativeUdpBindingSnapshot
{
    bool bound{};
    IpAddress address{};
    u16 port{};
    [[nodiscard]] bool operator==(const NativeUdpBindingSnapshot&) const = default;
};

struct NativeUdpPeerSnapshot
{
    bool associated{};
    IpAddress address{};
    u16 port{};
    [[nodiscard]] bool operator==(const NativeUdpPeerSnapshot&) const = default;
};

// Per-socket options (Linux SO_BROADCAST, SO_REUSEADDR, SO_KEEPALIVE and
// SO_BINDTODEVICE to the one interface). The runtime applies the receive timeout.
// Sending or connecting to a broadcast address needs `broadcast`. Overlapping
// bindings require mutual reuse-address or a same-owner reuse-port group.
struct NativeUdpOptions
{
    bool broadcast{}, reuse_address{}, keep_alive{}, bound_device{}, reuse_port{}, packet_info{};
    u64 receive_timeout_us{};
    u8 discover{1}, discover6{1};
    bool receive_error{}, receive_error6{}, packet_info6{}, receive_ttl{}, receive_hops{}, loop_device{};
    u8 multicast_ttl{1}, multicast_hops{1}, multicast_if{}, multicast_if6{};
    bool multicast_loop{true}, multicast_loop6{true};
    bool v6_only{true};
    [[nodiscard]] bool operator==(const NativeUdpOptions&) const = default;
};

// How an IPv4 or IPv6 destination leaves: by a unicast route, as an IPv4
// limited or directed broadcast, or not at all.
enum class NativeUdpRoute : u8
{
    unreachable,
    unicast,
    broadcast
};

struct UdpError
{
    IpAddress peer{}, offender{};
    u16 port{};
    wire::IcmpErrorClass error{};
    u8 type{}, code{}, quoted{};
    std::array<std::byte, 64> payload{};
};

struct NativeUdpDatagram
{
    IpAddress source{};
    u16 source_port{};
    wire::Bytes payload{};
    IpAddress destination{};
    u8 hops{64};
};

class NativeUdpService final
{
    friend class sched::ProcObserver;

public:
    static constexpr usize socket_capacity = 16;
    // Two slots per socket are guaranteed even when the burst pool is full.
    static constexpr usize queue_capacity = 2;
#ifdef OK_SMALL_UDP_POOL
    static constexpr usize burst_capacity = queue_capacity, shared_slots = 0, user_slots = 0;
#else
    static constexpr usize burst_capacity = 8;
    static constexpr usize shared_slots = 32, user_slots = 16;
#endif
    static constexpr usize datagrams = socket_capacity * queue_capacity + shared_slots;
    static constexpr usize datagram_capacity = 1472, fragmented_capacity = 4096;
    static constexpr usize frame_capacity = 1514;

    NativeUdpService() = default;

    explicit NativeUdpService(NativeUdpReadinessCapacity capacity)
        : readiness_sequence_{capacity}
    {
    }

    NativeUdpService(const NativeUdpService&) = delete;
    NativeUdpService& operator=(const NativeUdpService&) = delete;
    NativeUdpService(NativeUdpService&&) = delete;
    NativeUdpService& operator=(NativeUdpService&&) = delete;

    // With an attached interface, configure() also configures it from the
    // link: the local address as a /24, the peer as default gateway and
    // permanent neighbour, plus IPv6 link-local autoconfiguration. Routing
    // and neighbour resolution then replace the static peer checks; without
    // one the service keeps the static peer profile.
    Status attach_interface(EthernetInterface& interface);

    [[nodiscard]] EthernetInterface* interface() const
    {
        return interface_;
    }

    Status configure(NativeUdpLink link);
    // Interface mode only: the attached interface takes `config`; the static
    // peer fields stay unset and every route comes from the interface. The
    // configuration may omit IPv4 (an address acquired later, by DHCP):
    // datagrams then leave from 0.0.0.0 and only broadcasts reach sockets.
    Status configure(const InterfaceConfig& config);
    // A routed unicast destination or multicast on the active interface.
    [[nodiscard]] bool reachable(const IpAddress& destination) const;
    [[nodiscard]] NativeUdpRoute route(const IpAddress& destination) const;
    [[nodiscard]] bool local_address(const IpAddress& address) const;
    // IPv6 sockets need an attached interface and start v6-only.
    Result<u32> open(Family family = Family::ipv4, u32 uid = 0);
    [[nodiscard]] Result<Family> family(u32 handle) const;
    Status close(u32 handle);
    // Ports 1-1023 are the caller's policy (Linux CAP_NET_BIND_SERVICE: the
    // system call layers admit them for euid 0 only).
    Status bind(u32 handle, IpAddress address, u16 port);
    // Explicit canonical reservation; existing bind/frame ordering is unchanged.
    Status bind_ephemeral(u32 handle, IpAddress address);
    // Implicit reservation preserves an explicit address retained by disconnect.
    Status autobind(u32 handle);
    // A broadcast peer needs the broadcast option (denied otherwise).
    Status connect(u32 handle, IpAddress address, u16 port);
    Status disconnect(u32 handle);
    Result<bool> shutdown(u32 handle, u32 how);
    // Returns the frame length, or 0 for local delivery or a packet held
    // by the interface for neighbour resolution. An
    // IPv4 source is the socket's address, else the interface's current one,
    // else 0.0.0.0; a bound address the interface no longer holds is
    // invalid_argument (Linux EINVAL). Broadcast needs the option (denied).
    Result<usize> build_datagram(
        u32 handle,
        IpAddress destination,
        u16 port,
        wire::Bytes payload,
        std::span<std::byte> frame,
        IpAddress requested_source = {}
    );
    Result<NativeUdpFrame> ingest(wire::Bytes frame, std::span<std::byte> reply);
    // Refusals on connected sockets also reach the ordinary send/receive path.
    Result<bool> icmp_error(
        const IpAddress& local,
        u16 local_port,
        const IpAddress& peer,
        u16 peer_port,
        wire::IcmpErrorClass error,
        IpAddress offender = {},
        u8 type = 0,
        u8 code = 0,
        wire::Bytes quoted = {}
    );

    template <wire::AddressFamily Protocol>
    bool quoted_error(
        const wire::Icmp& message,
        const wire::IcmpQuote<Protocol>& q,
        wire::IcmpErrorClass error,
        IpAddress offender
    )
    {
        constexpr bool v4 = Protocol::version == 4;
        const auto body = message.body;
        if (body.size() < Protocol::header_size + 8 || q.protocol != wire::protocol_udp || !local_address(q.source)
            || error.kind == wire::IcmpErrorKind::none)
        {
            return false;
        }
        const usize header = v4 ? (wire::byte(body, 0) & 15u) * 4u : 40;
        const usize total = v4 ? wire::be16(body, 2) : 40u + wire::be16(body, 4);
        if (header < Protocol::header_size || header + 8 > body.size() || total < header + 8
            || (v4 && wire::checksum(body.first(header))))
        {
            return false;
        }
        const usize udp = wire::be16(body, header + 4);
        if (udp < 8 || (udp != total - header && !(v4 && (wire::be16(body, 6) & 0x2000) && udp > total - header)))
        {
            return false;
        }
        if (error.kind == wire::IcmpErrorKind::mtu)
        {
            if (v4 && !error.mtu)
            {
                // Old routers can omit the next-hop MTU.
                for (u32 plateau : {1492u, 1006u, 576u})
                {
                    if (plateau < total)
                    {
                        error.mtu = plateau;
                        break;
                    }
                }
            }
            if (!error.mtu || error.mtu >= total)
            {
                return false;
            }
        }
        auto taken = icmp_error(
            q.source,
            q.source_port,
            q.destination,
            q.destination_port,
            error,
            offender,
            message.type,
            message.code,
            body.first(std::min(total, body.size())).subspan(header + 8)
        );
        return taken && taken.value();
    }

    Result<UdpError> pop_error(u32 handle);
    Result<u16> path_mtu(u32 handle) const;
    // Returns and clears a pending error (success when none).
    Status take_error(u32 handle);
    // A complete IPv4 or IPv6 packet the interface accepted for a local address.
    Result<NativeUdpFrame> deliver(wire::Bytes packet);
    // Pure copied receive snapshot, including zero-length datagrams. No device
    // I/O, binding, payload borrow or queue reservation is performed.
    Result<NativeUdpReadiness> readiness(u32 handle) const;
    // Pure generation-checked copied state; available during terminal drainage.
    Result<NativeUdpBindingSnapshot> binding(u32 handle) const;
    Result<NativeUdpPeerSnapshot> peer(u32 handle) const;
    Result<NativeUdpOptions> options(u32 handle) const;
    Status membership(u32 handle, Membership action, IpAddress group, std::optional<IpAddress> source = {});
    Status set_options(u32 handle, NativeUdpOptions options);

    // One spare slot outside the queue quotas. A local send exchanges it for
    // a free slot. A destructive receive exchanges it for the head before
    // copyout, so even a reentrant enqueue cannot overwrite the result.
    class Transfer final
    {
    public:
        using Buffer = std::array<std::byte, datagram_capacity>;

        Transfer(NativeUdpService& service, Buffer& fallback)
            : service_(service)
            , fallback_(fallback)
            , owns_(!std::exchange(service.busy_, true))
        {
        }

        Transfer(const Transfer&) = delete;
        Transfer& operator=(const Transfer&) = delete;

        ~Transfer()
        {
            if (owns_)
            {
                service_.busy_ = false;
            }
        }

        // Valid until send commits. Nested operations use private storage.
        std::span<std::byte> send_buffer()
        {
            if (!owns_)
            {
                return fallback_;
            }
            return service_.messages_[service_.spare_].bytes;
        }

        // Refuse an oversized send before touching the user's payload.
        std::span<std::byte> send_buffer(u32 handle, const IpAddress& destination, usize size)
        {
            if (size <= datagram_capacity)
            {
                return send_buffer();
            }
            const auto* socket = service_.find(handle);
            if (!owns_ || !socket || !service_.large_send(socket->options, destination.unmapped()))
            {
                return {};
            }
            return service_.oversized_;
        }

        Result<usize> send(
            u32 handle,
            IpAddress destination,
            u16 port,
            usize size,
            std::span<std::byte> frame,
            IpAddress source = {},
            int hops = -1
        );

        // The view lasts until this transfer ends.
        Result<NativeUdpDatagram> receive(u32 handle, bool peek);

    private:
        NativeUdpService& service_;
        Buffer& fallback_;
        bool owns_;
    };

    Result<NativeUdpDatagram> peek(u32 handle) const;
    // Reports and clears a pending error before borrowing the head.
    Result<NativeUdpDatagram> receive_front(u32 handle);
    Status consume(u32 handle);
    [[nodiscard]] usize active_sockets() const;

    // Visits each socket once for queued data, errors, local writability
    // changes or close since the previous call.
    template <class Visit>
    requires requires(Visit& visit, u32 handle) { visit(handle); }
    usize take_changed(Visit&& visit)
    {
        usize count = 0;
        for (auto& socket : sockets_)
        {
            if (std::exchange(socket.changed, false))
            {
                mark_changed(socket);
            }
        }
        for (u32 pending = changes_; pending; pending &= pending - 1)
        {
            const auto i = lowest_bit(pending);
            changes_ &= ~(u32{1} << i);
            visit((sockets_[i].generation << 8) | static_cast<u32>(i + 1));
            ++count;
        }
        return count;
    }

    [[nodiscard]] bool changes_pending() const
    {
        if (changes_)
        {
            return true;
        }
        for (const auto& socket : sockets_)
        {
            if (socket.changed)
            {
                return true;
            }
        }
        return false;
    }

    // Whether socket slot `slot` (1-based, the UDP poll channel key) has a
    // readiness move take_changed has not visited yet: a wake its channel is
    // still owed (spec 4.10).
    [[nodiscard]] bool changed_slot(usize slot) const
    {
        return slot >= 1 && slot <= sockets_.size()
               && (sockets_[slot - 1].changed || (changes_ & (u32{1} << (slot - 1))));
    }

    [[nodiscard]] u64 dropped_frames() const
    {
        return dropped_frames_;
    }

    [[nodiscard]] const NativeUdpLink& link() const
    {
        return link_;
    }

    [[nodiscard]] bool configured() const
    {
        return configured_;
    }

    [[nodiscard]] Status status() const
    {
        return readiness_sequence_.terminal() ? Status::io_error("native UDP receive readiness is exhausted")
                                              : Status::success();
    }

private:
    bool large_send(const NativeUdpOptions& options, const IpAddress& destination) const
    {
        return interface_ && destination.v4() && !destination.loopback()
               && (options.discover == 0 || options.discover == 5);
    }

    friend class NativeTcpEthernetExecutor;
    friend class SocketIo;

    template <wire::AddressFamily Family>
    Result<NativeUdpFrame> deliver_ip(const typename Family::Packet& ip)
    {
        if (auto state = status(); !state)
        {
            return state;
        }
        if constexpr (Family::version == 4)
        {
            if (!ip.ttl)
            {
                return drop();
            }
        }
        else if (!ip.hop_limit)
        {
            return drop();
        }
        const auto udp = wire::udp<Family>(ip);
        // The receive queue keeps the static profile's requirements: a checksum
        // and no trailing bytes after the datagram.
        if (!udp || !udp.value().checksum_present
            || udp.value().payload.size() > (Family::version == 4 ? fragmented_capacity : datagram_capacity)
            || wire::be16(ip.payload, 4) != ip.payload.size())
        {
            return drop();
        }
        u8 hops;
        if constexpr (Family::version == 4)
        {
            hops = ip.ttl;
        }
        else
        {
            hops = ip.hop_limit;
        }
        auto queued = queue(ip.source, ip.destination, udp.value(), false, hops);
        if (queued && queued.value().kind == NativeUdpFrameKind::unbound && dropped_frames_ != ~u64{0})
        {
            ++dropped_frames_;
        }
        return queued;
    }

    struct Datagram
    {
        IpAddress source{}, destination{};
        u16 source_port{};
        u8 hops{}, large{};
        usize size{};
        std::array<std::byte, datagram_capacity> bytes{};
    };

    struct Socket
    {
        bool used{}, bound{}, retired{}, associated{}, port_locked{}, refused{};
        Family family{Family::ipv4};
        u32 generation{};
        u32 moves{};
        bool cached{}, changed{}, read_shutdown{}, write_shutdown{};
        u16 port{};
        IpAddress bound_address{}, address{};
        IpAddress peer_address{};
        u16 peer_port{};
        IpAddress path{}, last_peer{}, last_source{};
        u64 path_until{};
        u16 mtu{}, last_port{};
        std::array<UdpError, 4> errors{};
        u8 error_head{}, error_count{}, bind_order{};
        NativeUdpOptions options{};
        usize head{}, count{};
        std::array<u8, burst_capacity> queue{};
        usize owner{};
    };

    struct Owner
    {
        u32 uid{};
        usize sockets{}, extra{};
    };

    [[nodiscard]] Socket* find(u32 handle);
    [[nodiscard]] const Socket* find(u32 handle) const;
    [[nodiscard]] bool port_used(
        const IpAddress& address,
        u16 port,
        const Socket* joining,
        bool automatic = false
    ) const;
    [[nodiscard]] bool local_writable(const IpAddress& address) const;
    Status select_address(Socket& socket, const IpAddress& address);
    [[nodiscard]] Result<IpAddress> local_source(const IpAddress& address, const IpAddress& destination) const;
    [[nodiscard]] Result<u16> ephemeral_port(const Socket& socket, const IpAddress& address);
    NativeUdpFrame drop();
    Result<usize> build(
        u32 handle,
        IpAddress destination,
        u16 port,
        wire::Bytes payload,
        std::span<std::byte> frame,
        IpAddress requested_source,
        bool staged,
        int hops = -1
    );
    static bool matches(
        const Socket& socket,
        const IpAddress& source,
        const IpAddress& destination,
        const wire::Udp& udp
    );
    usize recipient(const IpAddress& source, const IpAddress& destination, const wire::Udp& udp) const;
    Result<NativeUdpFrame> queue(
        const IpAddress& source,
        const IpAddress& destination,
        const wire::Udp& udp,
        bool staged = false,
        u8 hops = 64
    );

    Result<NativeUdpFrame> enqueue(
        usize best,
        const IpAddress& source,
        const IpAddress& destination,
        const wire::Udp& udp,
        bool staged,
        u8 hops
    );
    u16 limit(const Socket& socket, const IpAddress& address) const;

    // Local moves use disjoint parts of the remaining sequence range.
    // Near exhaustion all calls use the original serialized counter.
    bool local_move(const Socket& socket) const
    {
        return socket.moves != ~u32{} && readiness_sequence_.remaining() >= u64{~u32{}} * socket_capacity;
    }

    bool advance_readiness();
    u64 sequence() const;

    void mark_changed(const Socket& socket)
    {
        static_assert(socket_capacity <= 32);
        changes_ |= u32{1} << (&socket - sockets_.data());
    }

    void set_port(Socket& socket, u16 port);
    void dequeue(Socket& socket);
    static Status pending_error(Socket& socket);
    Result<NativeUdpDatagram> front(const Socket& socket) const;
    Result<NativeUdpDatagram> receive_front(Socket* socket);

    u32 changes_{};
    static_assert(socket_capacity <= 16);
    std::array<u16, 16> ports_{};

    std::array<Socket, socket_capacity> sockets_{};
    std::array<Owner, socket_capacity> owners_{};
    std::array<Datagram, datagrams + 1> messages_{};
    static_assert(datagrams < 256);
    // Large datagrams still consume a queue slot. Only a transfer owner may stage one.
    std::array<std::array<std::byte, fragmented_capacity>, 2> large_{};
    std::array<bool, 2> occupied_{};
    std::array<std::byte, fragmented_capacity> oversized_{};
    std::array<std::byte, fragmented_capacity + 42> assembly_{};
    u8 spare_{datagrams};
    bool busy_{};
    std::array<u8, datagrams> free_{};
    usize returned_{}, next_{}, extra_{};
    NativeUdpLink link_{};
    EthernetInterface* interface_{};
    bool configured_{};
    u16 next_identifier_{0x9000};
    u16 next_ephemeral_{49152};
    u64 dropped_frames_{};
    NativeUdpReadinessSequence<> readiness_sequence_{};
};

} // namespace ok::net

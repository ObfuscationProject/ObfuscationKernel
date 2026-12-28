#pragma once

#include <ok/net/address.hpp>
#include <ok/net/icmp.hpp>
#include <ok/net/tcp_congestion.hpp>
#include <ok/net/tcp_wire.hpp>

#include <limits>

namespace ok::net::tcp
{
using wire::Bytes;
using wire::Ipv4;
using wire::TcpFields;
using namespace wire;

// Serial comparisons are valid for distances below half the sequence space.
inline constexpr bool before(u32 a, u32 b)
{
    return a != b && u32{b - a} < 0x80000000u;
}

inline constexpr bool after(u32 a, u32 b)
{
    return before(b, a);
}

inline constexpr bool between(u32 value, u32 first, u32 last)
{
    return u32{last - first} < 0x80000000u && u32{value - first} <= u32{last - first};
}

struct Endpoint
{
    IpAddress address{};
    u16 port{};
    bool operator==(const Endpoint&) const = default;

    [[nodiscard]] bool overlaps(Endpoint other) const
    {
        return port == other.port && address.overlaps(other.address);
    }
};
enum class State : u8
{
    closed,
    listen,
    syn_sent,
    syn_received,
    established,
    fin_wait_1,
    fin_wait_2,
    close_wait,
    closing,
    last_ack,
    time_wait
};
// The last four come from ICMP reports (RFC 1122 section 4.2.3.9).
enum class Failure : u8
{
    none,
    reset,
    refused,
    timed_out,
    aborted,
    host_unreachable,
    network_unreachable,
    prohibited,
    protocol
};
enum class Ingress : u8
{
    ignored,
    accepted,
    challenged,
    reset
};

struct PreparedPacket
{
    usize length{};
    u64 token{};
};

struct Snapshot
{
    State state{};
    Failure failure{};
    u32 send_unacknowledged{}, send_next{}, receive_next{};
    usize send_buffered{}, receive_buffered{};
    u16 peer_window{}, receive_window{}, peer_mss{};
    u64 retransmit_deadline{}, time_wait_deadline{}, rto_ms{};
    u8 retransmissions{};
    bool flight{}, eof{}, write_shutdown{}, prepared{}, listener_armed{};
    u32 congestion_window{}, slow_start_threshold{}, in_flight{};
    usize out_of_order{};
    u8 duplicate_acks{};
    bool recovering{};
    // The failure has not been reported yet (Linux sk_err is set).
    bool error_pending{};
    u64 receive_consumed{};
};

// One executor owns this noncopyable control block. Input and write bytes are
// copied before return; no wire/user span is retained. Each prepare grants one
// packet token, which must be completed before another state-changing operation.
// Caller owns emitted bytes; accepted device TX never releases the retained
// stream bytes. Only a validated peer ACK releases retransmittable storage.
// Several segments may be in flight, bounded by the peer window and the
// congestion window of the static `Congestion` policy. One retransmission
// timer covers [SND.UNA, SND.MAX); a timeout resends from SND.UNA. Segments
// beyond RCV.NXT are kept in the receive ring and joined when the gap fills.
template <
    usize SendCapacity = 4096,
    usize ReceiveCapacity = 4096,
    usize SegmentCapacity = 536,
    CongestionControl Congestion = NewReno>
class Connection final
{
    static_assert(SendCapacity > 0 && SendCapacity <= 65535);
    static_assert(ReceiveCapacity > 0 && ReceiveCapacity <= 65535);
    static_assert(SegmentCapacity > 0 && SegmentCapacity <= 1460);

public:
    static constexpr u64 ack_delay_ms = 40;
    static constexpr u64 msl_ms = 120000, max_rto_ms = 60000, fin_timeout_ms = 60000;
    static constexpr u8 max_retransmissions = 8, fast_retransmit_threshold = 3;
    static constexpr usize max_out_of_order = 4;
    // Constant-initializable: every open path starts from reset_fields().
    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;

    [[nodiscard]] Snapshot snapshot() const
    {
        return {
            state_,
            failure_,
            snd_una_,
            snd_nxt_,
            rcv_nxt_,
            tx_size_,
            rx_size_,
            peer_window_,
            window(),
            peer_mss_,
            rtx_.active ? rtx_.deadline : 0,
            time_wait_deadline_,
            rto_,
            rtx_.retries,
            rtx_.active && snd_max_ != snd_una_,
            eof_ || read_shutdown_,
            write_shutdown_,
            plan_.active,
            listener_armed_,
            cc_.window(),
            cc_.threshold(),
            outstanding(),
            out_of_order(),
            dupacks_,
            recovery_,
            failure_ != Failure::none && !error_reported_,
            receive_consumed_
        };
    }

    // Reports the connection's failure once, as Linux sock_error clears
    // sk_err; later calls see the closed connection without it. With `soft`
    // (SO_ERROR), a remembered soft ICMP error is taken when no failure is
    // pending, as sock_getsockopt falls back to sk_err_soft.
    Failure take_error(bool soft = false)
    {
        if (failure_ != Failure::none && !error_reported_)
        {
            error_reported_ = true;
            return failure_;
        }
        if (!soft)
        {
            return Failure::none;
        }
        const Failure remembered = soft_error_;
        soft_error_ = Failure::none;
        return remembered;
    }

    [[nodiscard]] Endpoint local() const
    {
        return local_;
    }

    [[nodiscard]] Endpoint peer() const
    {
        return peer_;
    }

    // ISS is supplied by the caller. This core provides no entropy and must not
    // be exposed to an untrusted network with a predictable sequence source.
    Status active_open(Endpoint local, Endpoint peer, u32 iss, u64 now, u16 mtu = 1500)
    {
        if (plan_.active || state_ != State::closed || rx_size_ || reset_pending_)
        {
            return Status::busy("TCP control block is in use");
        }
        if (!valid_endpoint(local) || !valid_endpoint(peer) || local.address.family != peer.address.family)
        {
            return Status::invalid_argument("invalid TCP endpoints");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        const auto limit = payload_limit(local, mtu);
        if (!limit)
        {
            return Status::overflow("TCP interface MTU cannot fit a SYN");
        }
        reset_fields(local, limit);
        peer_ = peer;
        start_sequence(iss);
        state_ = State::syn_sent;
        pending_syn_ = true;
        last_now_ = now;
        return Status::success();
    }

    Status passive_open(Endpoint local, u32 iss, u64 now, u16 mtu = 1500)
    {
        if (plan_.active || state_ != State::closed || rx_size_ || reset_pending_)
        {
            return Status::busy("TCP control block is in use");
        }
        if (!valid_endpoint(local))
        {
            return Status::invalid_argument("invalid TCP listener endpoint");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        const auto limit = payload_limit(local, mtu);
        if (!limit)
        {
            return Status::overflow("TCP interface MTU cannot fit a SYN");
        }
        reset_fields(local, limit);
        start_sequence(iss);
        state_ = State::listen;
        passive_ = true;
        listener_armed_ = true;
        last_now_ = now;
        return Status::success();
    }

    // A failed passive incarnation consumes its supplied ISS. The executor must
    // provide a fresh unpredictable value before the returned listener is used.
    Status rearm_listener(u32 iss, u64 now)
    {
        if (plan_.active || state_ != State::listen || listener_armed_ || reset_pending_)
        {
            return Status::busy("TCP listener is not awaiting a fresh ISS");
        }
        if (now < last_now_ || iss == iss_)
        {
            return Status::invalid_argument("fresh listener ISS and monotonic time required");
        }
        start_sequence(iss);
        listener_armed_ = true;
        last_now_ = now;
        return Status::success();
    }

    Status abort(Failure reason = Failure::aborted)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before abort");
        }
        rx_size_ = 0; // Explicit teardown leaves the control block reusable.
        terminate(reason);
        return Status::success();
    }

    Result<usize> write(Bytes input)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before write");
        }
        if (write_shutdown_ || (state_ != State::established && state_ != State::close_wait))
        {
            return Status::fault("TCP stream is not writable");
        }
        if (aliases_self(input))
        {
            return Status::invalid_argument("TCP write aliases control-block storage");
        }
        if (input.empty())
        {
            return usize{0};
        }
        const usize count = min(input.size(), SendCapacity - tx_size_);
        if (!count)
        {
            return Status::would_block("TCP send buffer is full");
        }
        for (usize i = 0; i < count; ++i)
        {
            tx_[(tx_head_ + tx_size_ + i) % SendCapacity] = input[i];
        }
        tx_size_ += count;
        return count;
    }

    // A serialized checked copy can preflight/copy output before consuming bytes.
    Result<usize> peek(std::span<std::byte> output, usize offset = 0) const
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before peek");
        }
        if (aliases_self(Bytes{output.data(), output.size()}))
        {
            return Status::invalid_argument("TCP peek aliases control-block storage");
        }
        if (!rx_size_ && failure_ != Failure::none)
        {
            return Status::fault("TCP stream failed");
        }
        if (output.empty())
        {
            return usize{0};
        }
        if (offset >= rx_size_)
        {
            return (eof_ || read_shutdown_) ? Result<usize>{usize{0}}
                                            : Result<usize>{Status::would_block("TCP receive buffer is empty")};
        }
        const usize count = min(output.size(), rx_size_ - offset);
        for (usize i = 0; i < count; ++i)
        {
            output[i] = rx_[(rx_head_ + offset + i) % ReceiveCapacity];
        }
        return count;
    }

    Result<usize> read(std::span<std::byte> output)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before read");
        }
        if (aliases_self(Bytes{output.data(), output.size()}))
        {
            return Status::invalid_argument("TCP read aliases control-block storage");
        }
        if (!rx_size_ && failure_ != Failure::none)
        {
            return Status::fault("TCP stream failed");
        }
        if (output.empty())
        {
            return usize{0};
        }
        if (!rx_size_)
        {
            return (eof_ || read_shutdown_) ? Result<usize>{usize{0}}
                                            : Result<usize>{Status::would_block("TCP receive buffer is empty")};
        }
        const usize count = min(output.size(), rx_size_);
        for (usize i = 0; i < count; ++i)
        {
            output[i] = rx_[(rx_head_ + i) % ReceiveCapacity];
        }
        consume(count);
        return count;
    }

    // The caller borrows at most two ring spans under the service gate.
    // Publish the whole range only after both copies succeed.
    template <bool Send, class Copy>
    requires requires(Copy& copy, std::conditional_t<Send, std::span<std::byte>, Bytes> span) {
        { copy(span, span) } -> std::same_as<Status>;
    }
    Result<usize> transfer(usize size, usize offset, bool peek_only, Copy&& copy)
    {
        if (plan_.active)
        {
            return Status::busy("TCP packet is prepared");
        }
        if constexpr (Send)
        {
            if (write_shutdown_ || (state_ != State::established && state_ != State::close_wait))
            {
                return Status::fault("TCP stream is not writable");
            }
            const usize count = min(size, SendCapacity - tx_size_);
            if (!count)
            {
                return size ? Result<usize>{Status::would_block("TCP send buffer is full")} : Result<usize>{usize{0}};
            }
            const usize start = (tx_head_ + tx_size_) % SendCapacity;
            const usize first = min(count, SendCapacity - start);
            auto ring = std::span{tx_};
            if (auto status = copy(ring.subspan(start, first), ring.first(count - first)); !status)
            {
                return status;
            }
            tx_size_ += count;
            return count;
        }
        else
        {
            if (offset > rx_size_ || (!peek_only && offset))
            {
                return Status::invalid_argument("TCP receive offset is invalid");
            }
            if (!rx_size_ && failure_ != Failure::none)
            {
                return Status::fault("TCP stream failed");
            }
            const usize count = min(size, rx_size_ - offset);
            if (!count)
            {
                return !size || eof_ || read_shutdown_
                           ? Result<usize>{usize{0}}
                           : Result<usize>{Status::would_block("TCP receive buffer is empty")};
            }
            const usize start = (rx_head_ + offset) % ReceiveCapacity;
            const usize first = min(count, ReceiveCapacity - start);
            const Bytes ring{rx_};
            if (auto status = copy(ring.subspan(start, first), ring.first(count - first)); !status)
            {
                return status;
            }
            if (count && !peek_only)
            {
                consume(count);
            }
            return count;
        }
    }

    Status shutdown_read()
    {
        return shutdown(true, false);
    }

    Status shutdown_write()
    {
        return shutdown(false, true);
    }

    // Only last close abandons the receive queue. SHUT_RD still allows
    // reads of queued data, including bytes received after shutdown.
    Status orphan(u64 now)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before close");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        if (orphaned_)
        {
            return {};
        }
        if (auto status = shutdown_write(); !status)
        {
            return status;
        }
        last_now_ = now;
        orphaned_ = true;
        if (rx_size_ || out_of_order())
        {
            reset_orphan(snd_nxt_);
        }
        else if (state_ == State::fin_wait_2)
        {
            fin_wait_deadline_ = deadline(now, fin_timeout_ms);
        }
        return {};
    }

    [[nodiscard]] bool reset_pending() const
    {
        return reset_pending_;
    }

    Status shutdown(bool read, bool write)
    {
        if (!read && !write)
        {
            return Status::invalid_argument("missing TCP shutdown direction");
        }
        if (state_ == State::closed || state_ == State::listen || state_ == State::syn_sent
            || state_ == State::syn_received || state_ == State::time_wait)
        {
            return Status::not_initialized("TCP stream is not connected");
        }
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before shutdown");
        }
        read_shutdown_ |= read;
        write_shutdown_ |= write;
        return {};
    }

    // This accepts complete IPv4 or IPv6 bytes, not caller-forged parsed
    // fields. The codecs validate IP and mandatory TCP checksums before any state.
    Result<Ingress> receive(Bytes packet, u64 now)
    {
        if (auto status = check_ingress(packet, now); !status)
        {
            return status;
        }
        if (wire::ip_version(packet) == 6)
        {
            auto ip = wire::ipv6(packet);
            if (!ip)
            {
                return ip.status();
            }
            auto tcp = wire::tcp<wire::Ipv6Family>(ip.value());
            if (!tcp)
            {
                return tcp.status();
            }
            return ingress(ip.value().source, ip.value().destination, tcp.value(), now);
        }
        auto ip = wire::ipv4(packet);
        if (!ip)
        {
            return ip.status();
        }
        auto tcp = wire::tcp(ip.value());
        if (!tcp)
        {
            return tcp.status();
        }
        return ingress(ip.value().source, ip.value().destination, tcp.value(), now);
    }

private:
    template <usize, usize, usize, usize, usize, usize, usize>
    friend class EndpointTable;

    Status check_ingress(Bytes packet, u64 now) const
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before ingress");
        }
        if (aliases_self(packet))
        {
            return Status::invalid_argument("TCP ingress aliases control-block storage");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        return {};
    }

    // Delay only while the peer still has room for another full segment.
    bool can_delay_ack(usize arriving = 0) const
    {
        return advertised_ >= arriving + local_mss_;
    }

    void consume(usize count)
    {
        rx_head_ = (rx_head_ + count) % ReceiveCapacity;
        rx_size_ -= count;
        receive_consumed_ += count;
        request_window_update();
    }

    void request_window_update()
    {
        if (!eof_ && state_ != State::closed && window() > advertised_
            && (!can_delay_ack() || window() >= advertised_ + (ReceiveCapacity + 1) / 2))
        {
            pending_ack_ = true;
        }
    }

    Result<Ingress> ingress(const IpAddress& from, const IpAddress& to, const wire::Tcp& seg, u64 now)
    {
        const auto& f = seg.fields;
        if (to != local_.address || f.destination_port != local_.port || !f.source_port)
        {
            return Ingress::ignored;
        }
        const Endpoint source{from, f.source_port};
        if (!valid_endpoint(source) || (state_ != State::listen && source != peer_))
        {
            return Ingress::ignored;
        }
        last_now_ = now;
        if (state_ == State::closed)
        {
            return Ingress::ignored;
        }
        // RFC 1337: a reset cannot assassinate TIME_WAIT or discard unread data.
        if (state_ == State::time_wait && (f.flags & tcp_rst))
        {
            return Ingress::ignored;
        }
        // URG semantics are not implemented. Do not silently deliver it as
        // ordinary stream data or claim urgent-pointer/socket compatibility.
        if (f.flags & tcp_urg)
        {
            return Status::unsupported("TCP urgent data is not supported by this bounded core");
        }
        if (state_ == State::listen)
        {
            if (f.flags & tcp_rst)
            {
                return Ingress::ignored;
            }
            if (f.flags & tcp_ack)
            {
                queue_reset(source, f.acknowledgment);
                return Ingress::accepted;
            }
            if (!(f.flags & tcp_syn) || (f.flags & tcp_fin))
            {
                return Ingress::ignored;
            }
            // SYN payload is left unacknowledged and must be retransmitted after
            // the handshake; this core does not negotiate TCP Fast Open.
            if (!listener_armed_)
            {
                return Status::not_initialized("passive incarnation requires a fresh ISS");
            }
            listener_armed_ = false;
            peer_ = source;
            irs_ = f.sequence;
            rcv_nxt_ = f.sequence + 1;
            peer_window_ = f.window;
            wl1_ = f.sequence;
            wl2_ = 0;
            negotiate_mss(seg);
            state_ = State::syn_received;
            pending_syn_ = true;
            return Ingress::accepted;
        }
        if (state_ == State::syn_sent)
        {
            const bool ack = (f.flags & tcp_ack) != 0;
            if (ack && (f.acknowledgment != iss_ + 1 || snd_max_ != iss_ + 1))
            {
                if (!(f.flags & tcp_rst))
                {
                    queue_reset(peer_, f.acknowledgment);
                }
                return Ingress::ignored;
            }
            if (f.flags & tcp_rst)
            {
                if (ack)
                {
                    terminate(Failure::refused);
                    return Ingress::reset;
                }
                return Ingress::ignored;
            }
            if (!(f.flags & tcp_syn) || (f.flags & tcp_fin))
            {
                return Ingress::ignored;
            }
            irs_ = f.sequence;
            rcv_nxt_ = f.sequence + 1;
            peer_window_ = f.window;
            wl1_ = f.sequence;
            wl2_ = ack ? f.acknowledgment : 0;
            negotiate_mss(seg);
            if (ack)
            {
                acknowledge(f.acknowledgment, now);
                state_ = State::established;
                if (syn_retried_ && rto_ < 3000)
                {
                    rto_ = 3000;
                }
                pending_syn_ = false;
                pending_ack_ = true;
                // No SYN payload is ACKed beyond the SYN sequence number.
            }
            else
            {
                state_ = State::syn_received;
                pending_syn_ = true;
            }
            return Ingress::accepted;
        }
        // Retain TIME_WAIT for duplicate FINs, including FIN's consumed sequence
        // just below RCV.NXT, instead of rejecting it as an old segment.
        if (state_ == State::time_wait && (f.flags & tcp_fin) && !(f.flags & (tcp_rst | tcp_syn)) && (f.flags & tcp_ack)
            && f.sequence + static_cast<u32>(seg.payload.size()) + 1 == rcv_nxt_)
        {
            if (!between(f.acknowledgment, snd_una_ - 65535u, snd_max_))
            {
                return challenge(now);
            }
            pending_ack_ = true;
            time_wait_deadline_ = deadline(now, 2 * msl_ms);
            return Ingress::accepted;
        }
        if (state_ == State::syn_received && passive_ && f.sequence == irs_ && (f.flags & tcp_syn)
            && !(f.flags & (tcp_ack | tcp_rst | tcp_fin)))
        {
            // A lost SYN-ACK must not elicit an ACK-only response: SYN-SENT
            // rejects it. Retain the original SYN sequence, and respect RTO.
            if (!rtx_.active || now >= rtx_.deadline)
            {
                pending_syn_ = true;
            }
            return Ingress::accepted;
        }
        if (state_ == State::syn_received && !passive_ && (f.flags & tcp_syn) && f.sequence == irs_
            && (f.flags & tcp_ack) && !(f.flags & (tcp_rst | tcp_fin)))
        {
            return receive_syn(seg, now);
        }
        const u32 length =
            static_cast<u32>(seg.payload.size()) + ((f.flags & tcp_syn) ? 1u : 0u) + ((f.flags & tcp_fin) ? 1u : 0u);
        if (!acceptable(f.sequence, length))
        {
            // Crossed probes can both advance RCV.NXT. Use the peer's hint
            // only to sequence a reply within bytes already submitted.
            if (!length && f.flags == tcp_ack && f.acknowledgment != snd_nxt_
                && between(f.acknowledgment, snd_una_, snd_max_))
            {
                if (!challenge_seen_ || now >= challenge_deadline_)
                {
                    correction_ = f.acknowledgment;
                    return challenge(now);
                }
            }
            else if (!(f.flags & tcp_rst))
            {
                pending_ack_ = true;
            }
            return Ingress::ignored;
        }
        if (f.flags & tcp_rst)
        {
            if (f.sequence != rcv_nxt_)
            {
                return challenge(now);
            }
            if (state_ == State::syn_received && passive_)
            {
                return_to_listen();
            }
            else
            {
                terminate(Failure::reset);
            }
            return Ingress::reset;
        }
        // A simultaneous-open SYN|ACK may repeat the already consumed peer SYN.
        // It is handled below by the dedicated duplicate-SYN path in receive_syn.
        if (f.flags & tcp_syn)
        {
            return receive_syn(seg, now);
        }
        if (!(f.flags & tcp_ack))
        {
            return Ingress::ignored;
        }
        if (!between(f.acknowledgment, snd_una_ - 65535u, snd_max_))
        {
            return challenge(now);
        }
        // Retransmitted bytes below RCV.NXT and a FIN alone are harmless.
        if (orphaned_ && state_ != State::time_wait && !seg.payload.empty()
            && after(f.sequence + static_cast<u32>(seg.payload.size()), rcv_nxt_))
        {
            reset_orphan(f.acknowledgment);
            return Ingress::reset;
        }
        const u32 previous_una = snd_una_;
        const u16 previous_window = peer_window_;
        if (state_ == State::syn_received)
        {
            if (f.acknowledgment != snd_max_ || snd_max_ != iss_ + 1)
            {
                queue_reset(peer_, f.acknowledgment);
                return Ingress::ignored;
            }
            acknowledge(f.acknowledgment, now);
            state_ = State::established;
            pending_syn_ = false;
            if (syn_retried_ && rto_ < 3000)
            {
                rto_ = 3000;
            }
        }
        else if (after(f.acknowledgment, snd_una_))
        {
            acknowledge(f.acknowledgment, now);
        }
        if (state_ == State::closed)
        {
            return Ingress::accepted;
        }
        if (between(f.acknowledgment, snd_una_, snd_max_)
            && (after(f.sequence, wl1_) || (f.sequence == wl1_ && !before(f.acknowledgment, wl2_))))
        {
            peer_window_ = f.window;
            wl1_ = f.sequence;
            wl2_ = f.acknowledgment;
            if (!peer_window_)
            {
                persist(PersistEvent::answer, now);
                dupacks_ = 0;
            }
            else
            {
                persist(PersistEvent::room, now);
            }
        }
        if (!peer_window_ && sending() && snd_max_ != snd_una_)
        {
            persist(PersistEvent::blocked, now);
        }
        // RFC 5681 section 2: a duplicate ACK carries no data, SYN or FIN,
        // repeats SND.UNA with data outstanding and leaves the window alone.
        if (peer_window_ && f.acknowledgment == previous_una && snd_una_ == previous_una && seg.payload.empty()
            && !(f.flags & (tcp_syn | tcp_fin)) && f.window == previous_window && after(snd_max_, snd_una_)
            && sent_data())
        {
            duplicate_ack();
        }
        if (state_ == State::time_wait)
        {
            return Ingress::ignored;
        }
        const auto start = rcv_nxt_;
        consume(seg, now);
        advertised_ -= min(advertised_, rcv_nxt_ - start);
        return Ingress::accepted;
    }

public:
    // An ICMP error about a segment this connection sent. It counts only when
    // the quoted sequence is still unacknowledged (Linux tcp_v4_err): a hard
    // error ends a handshake, a soft one is remembered and reported if the
    // connection times out, and an MTU report lowers the segment size.
    Result<bool> icmp_error(wire::IcmpErrorClass error, u32 quoted_sequence, u64 now)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before ICMP work");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        if (error.kind == wire::IcmpErrorKind::none || state_ == State::closed || state_ == State::listen
            || snd_max_ == snd_una_ || !between(quoted_sequence, snd_una_, snd_max_ - 1))
        {
            return false;
        }
        last_now_ = now;
        if (error.kind == wire::IcmpErrorKind::mtu)
        {
            const u32 header = local_.address.v6() ? 60 : 40, floor = local_.address.v6() ? 1280 : 576;
            const u32 mtu = error.mtu < floor ? floor : error.mtu;
            // The path limit is kept apart from the peer's MSS option, so a
            // report during the handshake survives the SYN-ACK (Linux pmtu).
            const u16 limit = static_cast<u16>(mtu - header < 0xffffU ? mtu - header : 0xffffU);
            const auto previous = segment();
            if (!path_mss_ || limit < path_mss_)
            {
                path_mss_ = limit;
            }
            if (segment() < previous)
            {
                adjust_window(previous);
                retransmit_head_ = sending() && outstanding() && rtx_.persist == Persist::off;
            }
            return true;
        }
        const Failure failure = icmp_failure(error.kind);
        if (error.hard && (state_ == State::syn_sent || state_ == State::syn_received))
        {
            if (state_ == State::syn_received && passive_)
            {
                return_to_listen();
            }
            else
            {
                terminate(failure);
            }
            return true;
        }
        soft_error_ = failure;
        return true;
    }

    // Absolute milliseconds. Zero asks for another output pass.
    [[nodiscard]] u64 next_deadline(u64 output_after = 0) const
    {
        u64 next = ~u64{0};
        if (state_ == State::time_wait)
        {
            next = time_wait_deadline_;
        }
        if (state_ == State::fin_wait_2 && orphaned_)
        {
            next = fin_wait_deadline_;
        }
        if (rtx_.active && !rtx_.due)
        {
            next = min64(next, rtx_.deadline);
        }
        if (ack_deadline_ && !pending_ack_)
        {
            next = min64(next, ack_deadline_);
        }
        Plan plan{};
        const bool start_persist =
            !peer_window_ && rtx_.persist == Persist::off && (tx_size_ || (write_shutdown_ && !fin_acknowledged_));
        if (reset_pending_ || pending_syn_ || pending_ack_ || rtx_.due
            || (sending() && (retransmit_head_ || start_persist || (peer_window_ && send_next(plan)))))
        {
            next = min64(next, route_.deadline > output_after ? route_.deadline : output_after);
        }
        return next;
    }

    Status tick(u64 now)
    {
        if (plan_.active)
        {
            return Status::busy("complete prepared TCP packet before timer work");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        if (timed_ && *timed_ == now)
        {
            return {};
        }
        timed_ = now;
        last_now_ = now;
        if (ack_deadline_ && now >= ack_deadline_)
        {
            pending_ack_ = true;
        }
        rtx_.due = rtx_.active && now >= rtx_.deadline;
        if (state_ == State::time_wait && now >= time_wait_deadline_)
        {
            state_ = State::closed;
            ack_deadline_ = 0;
            pending_ack_ = false;
            reset_pending_ = false;
        }
        if (rtx_.due && rtx_.retries >= max_retransmissions)
        {
            if (state_ == State::syn_received && passive_)
            {
                return_to_listen();
            }
            else
            {
                terminate(soft_error_ != Failure::none ? soft_error_ : Failure::timed_out);
            }
        }
        if (state_ == State::fin_wait_2 && orphaned_ && now >= fin_wait_deadline_)
        {
            terminate(Failure::timed_out);
        }
        return Status::success();
    }

    Result<std::optional<PreparedPacket>> prepare(
        std::span<std::byte> output,
        u64 now,
        u16 identification = 1,
        std::optional<u16> mtu = {}
    )
    {
        if (plan_.active)
        {
            return Status::busy("TCP packet token is outstanding");
        }
        if (aliases_self(Bytes{output.data(), output.size()}))
        {
            return Status::invalid_argument("TCP packet output aliases control-block storage");
        }
        const auto limit = mtu ? payload_limit(local_, *mtu) : local_mss_;
        if (!limit)
        {
            return Status::overflow("TCP interface MTU cannot fit a SYN");
        }
        const auto status = tick(now);
        if (!status)
        {
            return status;
        }
        if (limit != local_mss_)
        {
            update_mss(limit);
        }
        if (next_token_ == std::numeric_limits<u64>::max())
        {
            return Status::overflow("TCP packet token exhausted");
        }
        Plan next{};
        next.active = true;
        next.destination = peer_;
        if (!select_output(next, now))
        {
            return std::optional<PreparedPacket>{};
        }
        next.fields.source_port = local_.port;
        next.fields.destination_port = next.destination.port;
        next.fields.acknowledgment = (next.fields.flags & tcp_ack) ? rcv_nxt_ : 0;
        next.fields.window = window();
        const usize start = (tx_head_ + next.offset) % SendCapacity;
        const usize first = min(next.payload, SendCapacity - start);
        const Bytes ring{tx_};
        const auto data = ring.subspan(start, first), tail = ring.first(next.payload - first);
        const std::array<std::byte, 4> mss{
            std::byte{2},
            std::byte{4},
            std::byte{static_cast<u8>(local_mss_ >> 8)},
            std::byte{static_cast<u8>(local_mss_)}
        };
        const Bytes options = (next.fields.flags & tcp_syn) ? Bytes{mss} : Bytes{};
        auto built = local_.address.v6() ? wire::build_tcp<wire::Ipv6Family>(
                                               output,
                                               local_.address.ipv6(),
                                               next.destination.address.ipv6(),
                                               identification,
                                               64,
                                               next.fields,
                                               options,
                                               data,
                                               tail
                                           )
                                         : wire::build_tcp<wire::Ipv4Family>(
                                               output,
                                               local_.address.ipv4(),
                                               next.destination.address.ipv4(),
                                               identification,
                                               64,
                                               next.fields,
                                               options,
                                               data,
                                               tail
                                           );
        if (!built)
        {
            return built.status();
        }
        next.token = ++next_token_;
        plan_ = next;
        return std::optional<PreparedPacket>{PreparedPacket{built.value(), plan_.token}};
    }

    Status complete_transmit(u64 token, bool accepted, u64 now, bool route_failed = false)
    {
        if (!plan_.active || plan_.token != token)
        {
            return Status::invalid_argument("stale TCP packet token");
        }
        if (now < last_now_)
        {
            return Status::invalid_argument("TCP clock moved backward");
        }
        const Plan sent = plan_;
        plan_ = {};
        last_now_ = now;
        if (!accepted && !route_failed)
        {
            return Status::success();
        }
        // A reset is best effort and may address a different peer.
        if (sent.kind == Kind::reset)
        {
            reset_pending_ = false;
            return Status::success();
        }
        if (!accepted)
        {
            route_failure(now);
            return Status::success();
        }
        route_ = {};
        // Even a probe commits the advertised edge, but cannot retire an ACK.
        if (sent.fields.flags & tcp_ack)
        {
            advertised_ = sent.fields.window;
        }
        if (sent.kind == Kind::probe)
        {
            // SND.MAX accepts an advancing ACK. Keep SND.NXT usable for replies.
            if (sent.payload && snd_max_ == snd_una_)
            {
                snd_max_ = snd_una_ + 1;
            }
            persist(PersistEvent::submitted, now);
            return Status::success();
        }
        if (sent.fields.flags & tcp_ack)
        {
            correction_.reset();
            pending_ack_ = false;
            ack_deadline_ = 0;
        }
        if (sent.kind == Kind::ack)
        {
            return Status::success();
        }
        const u32 end = sent.fields.sequence + static_cast<u32>(sent.payload)
                        + ((sent.fields.flags & (tcp_syn | tcp_fin)) ? 1u : 0u);
        if (sent.kind == Kind::syn)
        {
            if (snd_max_ == iss_)
            {
                snd_nxt_ = snd_max_ = end;
                time(end, now);
                arm(now);
            }
            // Simultaneous open adds ACK to the retained initial SYN. Its timer
            // is restarted to avoid retrying less than one RTO after this send.
            // This ambiguous RTT sample is excluded by Karn's algorithm.
            else
            {
                rtt_timing_ = false;
                rtx_.due = false;
                rtx_.deadline = deadline(now, rto_);
            }
            pending_syn_ = false;
            return Status::success();
        }
        if (sent.kind == Kind::retry)
        {
            ++rtx_.retries;
            rtt_timing_ = false;
            rto_ = min64(rto_ * 2, max_rto_ms);
            rtx_.due = false;
            rtx_.deadline = deadline(now, rto_);
            if (sent.fields.flags & tcp_syn)
            {
                syn_retried_ = true;
                pending_syn_ = false;
                return Status::success();
            }
            // RFC 5681 section 3.1 and RFC 6582 section 3.2 step 4: collapse the
            // window, end recovery and resend everything after this segment. A
            // probe of a zero window is not a loss and keeps the window.
            if (peer_window_)
            {
                cc_.timeout(outstanding(), segment());
            }
            recover_ = snd_max_;
            recovery_ = retransmit_head_ = false;
            dupacks_ = 0;
            snd_nxt_ = end;
            return Status::success();
        }
        if (sent.kind == Kind::fast)
        {
            retransmit_head_ = false;
            rtt_timing_ = false;
            return Status::success();
        }
        data_sent_ = data_sent_ || sent.payload != 0;
        const bool fresh = !before(sent.fields.sequence, snd_max_);
        snd_nxt_ = end;
        if (after(end, snd_max_))
        {
            snd_max_ = end;
        }
        if (fresh)
        {
            time(end, now);
        }
        arm(now);
        if (sent.kind == Kind::fin && fresh)
        {
            state_ = state_ == State::close_wait ? State::last_ack : State::fin_wait_1;
        }
        return Status::success();
    }

private:
    enum class Kind : u8
    {
        ack,
        syn,
        data,
        fin,
        retry,
        reset,
        fast,
        probe
    };

    enum class Persist : u8
    {
        off,
        waiting,
        unanswered
    };
    enum class PersistEvent : u8
    {
        blocked,
        submitted,
        answer,
        room
    };

    struct Timer
    {
        bool active{};
        u64 deadline{};
        u8 retries{};
        bool due{};
        Persist persist{};
        u64 interval{};
    };

    struct RouteRetry
    {
        u64 deadline{};
        u8 failures{};
    };

    struct Plan
    {
        bool active{};
        u64 token{};
        Kind kind{};
        Endpoint destination{};
        TcpFields fields{};
        usize payload{}, offset{};
    };

    struct Range
    {
        u32 start{}, end{};
        bool fin{};
    };

    static constexpr usize min(usize a, usize b)
    {
        return a < b ? a : b;
    }

    static constexpr u64 min64(u64 a, u64 b)
    {
        return a < b ? a : b;
    }

    static constexpr u64 deadline(u64 now, u64 delay)
    {
        return now > std::numeric_limits<u64>::max() - delay ? std::numeric_limits<u64>::max() : now + delay;
    }

    static bool valid_endpoint(Endpoint ep)
    {
        return ep.port && ep.address.unicast();
    }

    static constexpr Failure icmp_failure(wire::IcmpErrorKind kind)
    {
        switch (kind)
        {
            case wire::IcmpErrorKind::refused:
                return Failure::refused;
            case wire::IcmpErrorKind::network_unreachable:
                return Failure::network_unreachable;
            case wire::IcmpErrorKind::prohibited:
                return Failure::prohibited;
            case wire::IcmpErrorKind::protocol:
                return Failure::protocol;
            default:
                return Failure::host_unreachable;
        }
    }

    bool aliases_self(Bytes input) const
    {
        if (input.empty())
        {
            return false;
        }
        const uptr destination = reinterpret_cast<uptr>(this), source = reinterpret_cast<uptr>(input.data());
        return source >= destination ? source - destination < sizeof(*this) : destination - source < input.size();
    }

    u16 window() const
    {
        // Keep the right edge fixed until the receiver can offer a useful increment.
        const usize free = ReceiveCapacity - rx_size_;
        const usize threshold = min(local_mss_, (ReceiveCapacity + 1) / 2);
        return static_cast<u16>(free >= advertised_ + threshold ? free : advertised_);
    }

    static u16 payload_limit(Endpoint local, u16 mtu)
    {
        const usize headers = local.address.v6() ? 60 : 40;
        const usize packet = local.address.loopback() ? 1500 : min(mtu, 1500);
        return packet < headers + 4 ? 0 : static_cast<u16>(min(SegmentCapacity, packet - headers));
    }

    u32 segment() const
    {
        const auto limit = min(local_mss_, peer_mss_);
        return static_cast<u32>(path_mss_ ? min(limit, path_mss_) : limit);
    }

    void adjust_window(u32 previous)
    {
        if (!data_sent_)
        {
            cc_.start(segment());
        }
        else if constexpr (requires { cc_.reduce_mss(previous, segment()); })
        {
            if (segment() < previous)
            {
                cc_.reduce_mss(previous, segment());
            }
        }
    }

    void update_mss(u16 limit)
    {
        const auto previous = segment();
        local_mss_ = limit;
        if (segment() != previous)
        {
            adjust_window(previous);
        }
        // A smaller MSS can make space freed by an earlier read usable.
        if (sending())
        {
            request_window_update();
            if (ack_deadline_ && !can_delay_ack())
            {
                pending_ack_ = true;
            }
        }
    }

    u32 outstanding() const
    {
        return snd_nxt_ - snd_una_;
    }

    // The FIN follows the last queued byte; it is in flight once SND.NXT passed it.
    u32 fin_sequence() const
    {
        return snd_una_ + static_cast<u32>(tx_size_);
    }

    bool fin_in_flight() const
    {
        return write_shutdown_ && snd_nxt_ == fin_sequence() + 1;
    }

    bool fin_sent() const
    {
        return write_shutdown_ && after(snd_max_, fin_sequence());
    }

    // Queued bytes already sent at least once up to SND.NXT, from SND.UNA.
    usize sent_data() const
    {
        return outstanding() - (fin_in_flight() ? 1u : 0u);
    }

    bool sending() const
    {
        return state_ == State::established || state_ == State::close_wait || state_ == State::fin_wait_1
               || state_ == State::closing || state_ == State::last_ack;
    }

    usize out_of_order() const
    {
        usize n{};
        for (usize i = 0; i < ooo_count_; ++i)
        {
            n += ooo_[i].end - ooo_[i].start;
        }
        return n;
    }

    void start_sequence(u32 iss)
    {
        iss_ = snd_una_ = snd_nxt_ = snd_max_ = recover_ = iss;
    }

    void time(u32 end, u64 now)
    {
        if (!rtt_timing_)
        {
            rtt_timing_ = true;
            rtt_sequence_ = end;
            rtt_sent_at_ = now;
        }
    }

    // RFC 9293 3.8.6.1 and RFC 1122 4.2.2.17. Data and FIN share one timer.
    void persist(PersistEvent event, u64 now)
    {
        // Columns: blocked, submitted (byte or FIN probe), answer, room.
        static constexpr Persist next[][4] = {
            {Persist::waiting, Persist::off, Persist::off, Persist::off},
            {Persist::waiting, Persist::unanswered, Persist::waiting, Persist::off},
            {Persist::unanswered, Persist::unanswered, Persist::waiting, Persist::off}
        };
        const auto previous = rtx_.persist;
        const auto state = next[static_cast<usize>(previous)][static_cast<usize>(event)];
        if (previous == Persist::off && state == Persist::waiting)
        {
            // A shrinking window can cover an earlier flight. Preserve SND.MAX.
            // Resumption owns the whole flight, including any recovery hole.
            if (recovery_)
            {
                cc_.exit_recovery(snd_max_ - snd_una_, segment());
                recovery_ = false;
            }
            dupacks_ = 0;
            snd_nxt_ = snd_una_;
            rtt_timing_ = retransmit_head_ = false;
            rtx_ = {true, deadline(now, rto_), 0, false, state, rto_};
        }
        else if (previous != Persist::off && state == Persist::off)
        {
            // Reopening retires the old deadline even if resubmission blocks.
            rtx_ = {};
        }
        else if (event == PersistEvent::submitted)
        {
            // Silence uses the same terminal retry check in tick() as ordinary loss.
            if (previous == Persist::unanswered)
            {
                ++rtx_.retries;
            }
            rtx_.interval = min64(2 * rtx_.interval, max_rto_ms);
            rtx_.deadline = deadline(now, rtx_.interval);
            rtx_.due = false;
        }
        else if (event == PersistEvent::answer)
        {
            rtx_.retries = 0;
        }
        rtx_.persist = state;
    }

    void arm(u64 now)
    {
        if (!rtx_.active)
        {
            rtx_ = {true, deadline(now, rto_), 0};
        }
    }

    bool head(Plan& next)
    {
        // A larger MTU can fit more of the original flight in one timeout retry.
        const usize sent = next.kind == Kind::retry ? min(tx_size_, snd_max_ - snd_una_) : sent_data();
        const usize data = min(sent, min(segment(), peer_window_));
        if (data)
        {
            next.payload = data;
            next.offset = 0;
            next.fields.flags = tcp_ack | tcp_psh;
            return true;
        }
        if (fin_in_flight())
        {
            next.fields.flags = tcp_fin | tcp_ack;
            return true;
        }
        return false;
    }

    // A missing route spends no sequence space or wire retry budget.
    void route_failure(u64 now)
    {
        if (route_.failures == max_retransmissions)
        {
            if (state_ == State::syn_received && passive_)
            {
                return_to_listen();
            }
            else if (state_ == State::time_wait)
            {
                // Keep the tuple reserved for the rest of 2MSL.
                pending_ack_ = false;
                ack_deadline_ = 0;
                route_ = {};
            }
            else
            {
                terminate(Failure::network_unreachable);
            }
            return;
        }
        // Allow a link transition to recover on the next clock tick.
        const u64 delay = route_.failures ? min64(1000ull << (route_.failures - 1), max_rto_ms) : 1;
        route_.deadline = deadline(now, delay);
        ++route_.failures;
    }

    bool select_output(Plan& next, u64 now)
    {
        if (now < route_.deadline)
        {
            return false;
        }
        const bool syn_outstanding = state_ == State::syn_sent || state_ == State::syn_received;
        const u8 syn_flags = static_cast<u8>(tcp_syn | (state_ == State::syn_received ? tcp_ack : 0));
        if (reset_pending_)
        {
            next.kind = Kind::reset;
            next.destination = reset_peer_;
            next.fields.sequence = reset_seq_;
            next.fields.flags = tcp_rst;
        }
        else if (pending_syn_)
        {
            next.kind = (rtx_.active && passive_) ? Kind::retry : Kind::syn;
            next.fields.sequence = iss_;
            next.fields.flags = syn_flags;
        }
        else if (rtx_.due && rtx_.persist == Persist::off)
        {
            next.kind = Kind::retry;
            next.fields.sequence = snd_una_;
            if (syn_outstanding)
            {
                next.fields.flags = syn_flags;
            }
            else if (!head(next))
            {
                return false;
            }
        }
        else if (retransmit_head_ && sending() && rtx_.persist == Persist::off)
        {
            next.kind = Kind::fast;
            next.fields.sequence = snd_una_;
            if (!head(next))
            {
                retransmit_head_ = false;
                return false;
            }
        }
        else if (sending() && peer_window_ && send_next(next))
        {
            return true;
        }
        else
        {
            if (sending() && !peer_window_ && (tx_size_ || (write_shutdown_ && !fin_acknowledged_)))
            {
                persist(PersistEvent::blocked, now);
            }
            const bool probe = rtx_.persist != Persist::off && rtx_.due;
            // A peer can reject a probe before processing its ACK.
            if (pending_ack_ || (probe && ack_deadline_))
            {
                next.kind = Kind::ack;
                next.fields.sequence = correction_.value_or(snd_nxt_);
                next.fields.flags = tcp_ack;
            }
            else if (probe)
            {
                next.kind = Kind::probe;
                next.payload = tx_size_ ? 1 : 0;
                // Probe an unsent FIN with an old sequence, consuming no credit.
                next.fields.sequence = tx_size_ ? snd_una_ : snd_una_ - 1;
                next.fields.flags = tx_size_ ? tcp_ack | tcp_psh : tcp_ack;
            }
            else
            {
                return false;
            }
        }
        return true;
    }

    // Ordinary output spends both congestion and peer credit.
    bool send_next(Plan& next) const
    {
        const usize sent = sent_data(), unsent = tx_size_ > sent ? tx_size_ - sent : 0;
        const u32 limit = cc_.window() < peer_window_ ? cc_.window() : peer_window_;
        const u32 usable = limit > outstanding() ? limit - outstanding() : 0;
        next.fields.sequence = snd_nxt_;
        if (unsent && usable)
        {
            next.kind = Kind::data;
            next.fields.flags = tcp_ack | tcp_psh;
            next.offset = sent;
            next.payload = min(min(unsent, segment()), usable);
            return true;
        }
        const bool fin_pending = !unsent && write_shutdown_ && snd_nxt_ == fin_sequence() && !fin_acknowledged_;
        if (fin_pending && usable)
        {
            next.kind = Kind::fin;
            next.fields.flags = tcp_fin | tcp_ack;
            return true;
        }
        return false;
    }

    bool acceptable(u32 seq, u32 length) const
    {
        const u32 wnd = window();
        const auto in = [this, wnd](u32 value) { return u32{value - rcv_nxt_} < wnd; };
        if (!length)
        {
            return wnd ? in(seq) : seq == rcv_nxt_;
        }
        return wnd && (in(seq) || in(seq + length - 1));
    }

    Ingress challenge(u64 now)
    {
        // Per-connection bounded challenge rate; executor must add global limits.
        if (!challenge_seen_ || now >= challenge_deadline_)
        {
            pending_ack_ = true;
            challenge_seen_ = true;
            challenge_deadline_ = deadline(now, 1000);
        }
        return Ingress::challenged;
    }

    void queue_reset(Endpoint destination, u32 seq)
    {
        reset_pending_ = true;
        reset_peer_ = destination;
        reset_seq_ = seq;
    }

    void reset_orphan(u32 sequence)
    {
        rx_size_ = 0;
        terminate(Failure::aborted);
        queue_reset(peer_, sequence);
    }

    void negotiate_mss(const wire::Tcp& seg)
    {
        peer_mss_ = 536;
        wire::TcpOptions cursor{seg.options, seg.fields.flags};
        for (;;)
        {
            auto option = cursor.next();
            if (!option || !option.value())
            {
                break;
            }
            if (option.value()->kind == 2)
            {
                const u16 value = wire::be16(option.value()->data, 0);
                if (value)
                {
                    peer_mss_ = value;
                    break;
                }
            }
        }
        cc_.start(segment());
    }

    Ingress receive_syn(const wire::Tcp& seg, u64 now)
    {
        const auto& f = seg.fields;
        if (state_ == State::syn_received && !passive_ && f.sequence == irs_ && (f.flags & tcp_ack)
            && !(f.flags & tcp_fin) && f.acknowledgment == snd_max_ && snd_max_ == iss_ + 1)
        {
            acknowledge(f.acknowledgment, now);
            state_ = State::established;
            pending_syn_ = false;
            peer_window_ = f.window;
            wl1_ = f.sequence;
            wl2_ = f.acknowledgment;
            pending_ack_ = true;
            if (syn_retried_ && rto_ < 3000)
            {
                rto_ = 3000;
            }
            return Ingress::accepted;
        }
        return challenge(now);
    }

    void sample_rtt(u64 sample)
    {
        // RFC 6298: G=1 ms; fixed-point SRTT/RTTVAR, variance updated first.
        sample = min64(sample, max_rto_ms * 1024);
        if (!rtt_known_)
        {
            srtt8_ = sample * 8;
            variance4_ = sample * 2;
            rtt_known_ = true;
        }
        else
        {
            const u64 old_srtt = srtt8_ / 8;
            const u64 error = old_srtt > sample ? old_srtt - sample : sample - old_srtt;
            variance4_ = (3 * variance4_ + 4 * error) / 4;
            srtt8_ = (7 * srtt8_ + sample * 8) / 8;
        }
        const u64 computed = (srtt8_ + 7) / 8 + (variance4_ ? variance4_ : 1);
        rto_ = min64(computed < 1000 ? 1000 : computed, max_rto_ms);
    }

    void acknowledge(u32 ack, u64 now)
    {
        if (!after(ack, snd_una_) || after(ack, snd_max_))
        {
            return;
        }
        const bool syn = state_ == State::syn_sent || state_ == State::syn_received;
        const bool fin = fin_sent() && ack == fin_sequence() + 1;
        const u32 data = (ack - snd_una_) - (syn ? 1u : 0u) - (fin ? 1u : 0u);
        const usize released = min(data, tx_size_);
        tx_head_ = (tx_head_ + released) % SendCapacity;
        tx_size_ -= released;
        if (rtt_timing_ && !before(ack, rtt_sequence_))
        {
            sample_rtt(now - rtt_sent_at_);
            rtt_timing_ = false;
        }
        // A SYN-ACK already supplied the window starting after our SYN.
        if (!syn)
        {
            peer_window_ -= min(peer_window_, ack - snd_una_);
        }
        snd_una_ = ack;
        // A late ACK can retire the last work that needed the failed route.
        if (snd_una_ == snd_max_ && !tx_size_ && (!write_shutdown_ || fin || fin_acknowledged_) && !pending_ack_
            && !ack_deadline_)
        {
            route_ = {};
        }
        // A queued fast retransmission belonged to the old head.
        retransmit_head_ = false;
        correction_.reset();
        if (before(snd_nxt_, snd_una_))
        {
            snd_nxt_ = snd_una_;
        }
        // Progress means the path works: forget a remembered soft error (Linux tcp_ack).
        soft_error_ = Failure::none;
        if (fin)
        {
            fin_acknowledged_ = true;
        }
        dupacks_ = 0;
        if (recovery_)
        {
            // RFC 6582 section 3.2 steps 5 and 6.
            if (!before(ack, recover_))
            {
                recovery_ = false;
                cc_.exit_recovery(snd_max_ - snd_una_, segment());
            }
            else
            {
                cc_.partial(static_cast<u32>(released), segment());
                retransmit_head_ = outstanding() != 0;
            }
        }
        else if (released)
        {
            cc_.acknowledged(static_cast<u32>(released), segment());
        }
        rtx_.retries = 0;
        if (snd_una_ == snd_max_ || (!outstanding() && rtx_.persist == Persist::off))
        {
            rtx_ = {};
        }
        else
        {
            rtx_.due = false;
            rtx_.deadline = deadline(now, rto_);
        }
        if (fin)
        {
            if (state_ == State::fin_wait_1)
            {
                state_ = State::fin_wait_2;
                fin_wait_deadline_ = deadline(now, fin_timeout_ms);
            }
            else if (state_ == State::closing)
            {
                enter_time_wait(now);
            }
            else if (state_ == State::last_ack)
            {
                state_ = State::closed;
                ack_deadline_ = 0;
                pending_ack_ = false;
            }
        }
    }

    void duplicate_ack()
    {
        if (dupacks_ != 0xff)
        {
            ++dupacks_;
        }
        if (recovery_)
        {
            cc_.duplicate(segment());
            return;
        }
        // RFC 6582 section 3.2 step 2: one recovery per window of data.
        if (dupacks_ == fast_retransmit_threshold && after(snd_una_, recover_))
        {
            cc_.enter_recovery(snd_max_ - snd_una_, segment());
            recover_ = snd_max_;
            recovery_ = true;
            retransmit_head_ = true;
        }
    }

    void consume(const wire::Tcp& seg, u64 now)
    {
        const auto& f = seg.fields;
        const bool fin = (f.flags & tcp_fin) != 0;
        if (seg.payload.empty() && !fin)
        {
            return;
        }
        // RFC 5681 4.2: ACK above a hole and on every partial or complete fill.
        if (pending_ack_ || ack_deadline_ || fin || eof_ || ooo_count_ || f.sequence != rcv_nxt_
            || seg.payload.size() < local_mss_ || !can_delay_ack(seg.payload.size())
            || seg.payload.size() >= 2u * local_mss_)
        {
            pending_ack_ = true;
        }
        else
        {
            ack_deadline_ = deadline(now, ack_delay_ms);
        }
        if (eof_)
        {
            return;
        }
        u32 sequence = f.sequence;
        Bytes data = seg.payload;
        if (before(sequence, rcv_nxt_))
        {
            const u32 skip = rcv_nxt_ - sequence;
            if (skip > data.size())
            {
                return;
            }
            data = data.subspan(skip);
            sequence = rcv_nxt_;
        }
        const usize free = window(), offset = u32{sequence - rcv_nxt_};
        if (offset >= free)
        {
            return;
        }
        const usize count = min(data.size(), free - offset);
        for (usize i = 0; i < count; ++i)
        {
            rx_[(rx_head_ + rx_size_ + offset + i) % ReceiveCapacity] = data[i];
        }
        const bool closes = fin && count == data.size() && offset + count < free;
        if (offset)
        {
            remember(sequence, sequence + static_cast<u32>(count), closes);
            return;
        }
        rx_size_ += count;
        rcv_nxt_ += static_cast<u32>(count);
        bool final = closes;
        // Join every kept segment the new bytes reached.
        for (bool joined = true; joined;)
        {
            joined = false;
            for (usize i = 0; i < ooo_count_; ++i)
            {
                const Range range = ooo_[i];
                if (after(range.start, rcv_nxt_))
                {
                    continue;
                }
                if (after(range.end, rcv_nxt_))
                {
                    rx_size_ += range.end - rcv_nxt_;
                    rcv_nxt_ = range.end;
                    final = false;
                }
                if (range.fin && range.end == rcv_nxt_)
                {
                    final = true;
                }
                ooo_[i] = ooo_[--ooo_count_];
                joined = true;
                break;
            }
        }
        if (final)
        {
            ++rcv_nxt_;
            eof_ = true;
            ooo_count_ = 0;
            if (state_ == State::established)
            {
                state_ = State::close_wait;
            }
            else if (state_ == State::fin_wait_1)
            {
                state_ = State::closing;
            }
            else if (state_ == State::fin_wait_2)
            {
                enter_time_wait(now);
            }
        }
    }

    // Keeps an out-of-order range, merged with those it overlaps or touches.
    // Without a free record the bytes stay unclaimed and are resent by the peer.
    void remember(u32 start, u32 end, bool fin)
    {
        if (start == end && !fin)
        {
            return;
        }
        for (usize i = 0; i < ooo_count_;)
        {
            const Range r = ooo_[i];
            if (before(end, r.start) || before(r.end, start))
            {
                ++i;
                continue;
            }
            const u32 first = before(r.start, start) ? r.start : start, last = after(r.end, end) ? r.end : end;
            fin = (fin && end == last) || (r.fin && r.end == last);
            start = first;
            end = last;
            ooo_[i] = ooo_[--ooo_count_];
        }
        if (ooo_count_ < max_out_of_order)
        {
            ooo_[ooo_count_++] = {start, end, fin};
        }
    }

    void enter_time_wait(u64 now)
    {
        state_ = State::time_wait;
        time_wait_deadline_ = deadline(now, 2 * msl_ms);
        rtx_ = {};
    }

    void terminate(Failure reason)
    {
        state_ = State::closed;
        failure_ = reason;
        error_reported_ = false;
        tx_size_ = 0; // Deliver in-order bytes before the pending error.
        ooo_count_ = 0;
        rtx_ = {};
        ack_deadline_ = 0;
        pending_syn_ = pending_ack_ = reset_pending_ = retransmit_head_ = false;
        write_shutdown_ = true;
    }

    void return_to_listen()
    {
        const u32 iss = iss_;
        reset_fields(local_, local_mss_);
        start_sequence(iss);
        state_ = State::listen;
        passive_ = true;
    }

    void reset_fields(Endpoint local, u16 limit)
    {
        local_ = local;
        local_mss_ = limit;
        data_sent_ = false;
        route_ = {};
        advertised_ = 0;
        receive_consumed_ = 0;
        timed_.reset();
        correction_.reset();
        ack_deadline_ = 0;
        orphaned_ = read_shutdown_ = false;
        state_ = State::closed;
        failure_ = Failure::none;
        peer_ = {};
        tx_head_ = tx_size_ = rx_head_ = rx_size_ = 0;
        snd_una_ = snd_nxt_ = snd_max_ = rcv_nxt_ = irs_ = iss_ = wl1_ = wl2_ = recover_ = 0;
        peer_window_ = 0;
        peer_mss_ = 536;
        rtx_ = {};
        plan_ = {};
        rto_ = 1000;
        srtt8_ = variance4_ = time_wait_deadline_ = fin_wait_deadline_ = 0;
        passive_ = pending_syn_ = pending_ack_ = reset_pending_ = eof_ = write_shutdown_ = rtt_known_ = syn_retried_ =
            false;
        challenge_seen_ = listener_armed_ = rtt_timing_ = recovery_ = retransmit_head_ = fin_acknowledged_ = false;
        challenge_deadline_ = rtt_sent_at_ = 0;
        rtt_sequence_ = 0;
        dupacks_ = 0;
        ooo_count_ = 0;
        soft_error_ = Failure::none;
        error_reported_ = false;
        path_mss_ = 0;
        cc_ = {};
        cc_.start(segment());
        // Packet token generation and monotonic time survive control-block reuse.
    }

    State state_{State::closed};
    Failure failure_{Failure::none}, soft_error_{Failure::none};
    Endpoint local_{}, peer_{}, reset_peer_{};
    bool error_reported_{}, data_sent_{};
    u16 local_mss_{SegmentCapacity}, path_mss_{};
    std::array<std::byte, SendCapacity> tx_{};
    std::array<std::byte, ReceiveCapacity> rx_{};
    usize tx_head_{}, tx_size_{}, rx_head_{}, rx_size_{};
    u32 snd_una_{}, snd_nxt_{}, snd_max_{}, rcv_nxt_{}, iss_{}, irs_{}, wl1_{}, wl2_{}, reset_seq_{}, recover_{},
        rtt_sequence_{};
    u16 peer_window_{}, peer_mss_{536};
    Timer rtx_{};
    RouteRetry route_{};
    Plan plan_{};
    u64 rto_{1000}, srtt8_{}, variance4_{}, last_now_{}, next_token_{}, time_wait_deadline_{}, fin_wait_deadline_{},
        challenge_deadline_{};
    std::optional<u64> timed_{};
    std::optional<u32> correction_{};
    usize advertised_{};
    u64 receive_consumed_{};
    u64 rtt_sent_at_{}, ack_deadline_{};
    bool read_shutdown_{}, orphaned_{};
    bool passive_{}, pending_syn_{}, pending_ack_{}, reset_pending_{}, eof_{}, write_shutdown_{}, rtt_known_{},
        syn_retried_{}, challenge_seen_{}, listener_armed_{};
    bool rtt_timing_{}, recovery_{}, retransmit_head_{}, fin_acknowledged_{};
    u8 dupacks_{};
    std::array<Range, max_out_of_order> ooo_{};
    usize ooo_count_{};
    Congestion cc_{};
};
} // namespace ok::net::tcp

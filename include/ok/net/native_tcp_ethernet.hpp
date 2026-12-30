#pragma once
#include <ok/net/native_udp_executor.hpp>
#include <ok/net/tcp_stream_wait.hpp>

namespace ok::net
{
struct TcpEthernetState
{
    bool retired{};
    usize credit{}, controls{};
    u64 received{}, tcp_received{}, udp_received{}, submitted{}, dropped{}, dropped_control{};
    StatusCode cause{StatusCode::ok};
    // Another device pass is needed to drain RX or finish DAD.
    bool receive_backlog{};
    // ICMP errors a TCP connection or UDP socket took.
    u64 icmp_errors{};
    u64 credit_returns{};
};

// Without a device event, only a blocked backlog needs a TX sample.
// Closes, protocol timers and queued segments still run on every pass.
// `source` is credited to TCP waiters the pass's frames made ready.
struct LinkPass
{
    bool device{true};
    sched::WakeSource source{sched::WakeSource::poll};
    bool transmit_backlog{};
};

// Sole copied RX consumer of the link. Do not run the standalone UDP executor
// against the same RX queue. OS owns the actual Ethernet/DMA driver; the UDP
// service's attached interface owns link control, routing and resolution.
class NativeTcpEthernetExecutor final
{
public:
    static constexpr usize budget = 8, maximum_credit = 8, control_capacity = EthernetInterface::control_capacity;
    NativeTcpEthernetExecutor() = default;
    NativeTcpEthernetExecutor(const NativeTcpEthernetExecutor&) = delete;
    NativeTcpEthernetExecutor& operator=(const NativeTcpEthernetExecutor&) = delete;
    NativeTcpEthernetExecutor(NativeTcpEthernetExecutor&&) = delete;
    NativeTcpEthernetExecutor& operator=(NativeTcpEthernetExecutor&&) = delete;

    [[nodiscard]] TcpEthernetState state() const
    {
        return {
            retired_,
            credit_,
            controls_,
            received_,
            tcp_received_,
            udp_received_,
            submitted_,
            dropped_,
            dropped_control_,
            cause_,
            backlog_,
            icmp_errors_,
            credit_returns_
        };
    }

    // Direct UDP and both backlog flushes share the driver's ring.
    Status datagram_submission(Status result)
    {
        if (result && credit_)
        {
            --credit_;
        }
        else if (result.code() == StatusCode::would_block)
        {
            credit_ = 0;
        }
        return result;
    }

    Status retire(NativeTcpStreamService& tcp, TcpStreamWaits& waits, Status cause)
    {
        const auto drained = tcp.endpoints().retire();
        if (!drained)
        {
            return drained;
        }
        retired_ = true;
        credit_ = controls_ = 0;
        cause_ = cause.code();
        const auto wake = waits.poll();
        if (!wake)
        {
            return wake;
        }
        return Status::io_error("TCP Ethernet executor is retired");
    }

    template <NativeUdpTransport Transport, tcp::IssSource Source>
    Status poll(
        NativeTcpStreamService& tcp,
        NativeUdpService& udp,
        TcpStreamWaits& waits,
        Transport& transport,
        Source& iss,
        u64 now,
        LinkPass pass = {}
    )
    {
        if (retired_)
        {
            return Status::io_error("TCP Ethernet executor is retired");
        }
        if (!udp.configured())
        {
            return Status::not_initialized("TCP Ethernet link is unconfigured");
        }
        auto* nic = udp.interface();
        if (!nic || !nic->configured())
        {
            return Status::not_initialized("TCP Ethernet link has no interface");
        }
        if (tcp.endpoints().prepared())
        {
            return Status::busy("TCP external packet ticket must complete first");
        }
        const auto sync_mtu = [&] { return tcp.endpoints().set_interface_mtu(nic->config().mtu, nic->ipv6_mtu()); };
        if (auto status = sync_mtu(); !status)
        {
            return status;
        }
        if (auto drained = tcp.drain_closes(); !drained)
        {
            return drained;
        }
        if (auto timed = tcp.endpoints().tick(now); !timed)
        {
            return timed;
        }
        if (auto status = tcp.endpoints().loopback(now, iss); !status)
        {
            return status;
        }
        backlog_ = false;
        if (pass.device || pass.transmit_backlog)
        {
            auto reaped = transport.reap(budget);
            if (!reaped)
            {
                return retire(tcp, waits, reaped.status());
            }
            if (reaped.value().completed > budget || reaped.value().credit > maximum_credit)
            {
                return retire(tcp, waits, Status::io_error("Ethernet TX ledger exceeds its contract"));
            }
            // Free descriptors on an unplugged device are not transmit
            // credit. A carrier event reopens output with the next sample.
            const auto usable = reaped.value().carrier ? reaped.value().credit : 0;
            if (!credit_ && usable)
            {
                ++credit_returns_;
            }
            credit_ = usable;
            nic->set_carrier(reaped.value().carrier, now);
        }
        usize remaining = budget;
        std::array<bool, NativeTcpStreamService::Table::connection_slots> skipped{};
        const auto transmit = [&](std::optional<usize> reply) -> Result<bool>
        {
            auto prepared =
                tcp.endpoints().prepare_packet(std::span{outgoing_}.subspan(14), now, false, false, reply, skipped);
            if (!prepared)
            {
                return retire(tcp, waits, prepared.status());
            }
            if (!prepared.value())
            {
                return false;
            }
            --remaining;
            const auto packet = *prepared.value();
            // Zero length means the neighbour queue owns the packet.
            auto framed = nic->output(outgoing_, packet.length, true);
            if (!framed || !framed.value())
            {
                bool route_failed = false;
                if (!framed)
                {
                    // Local failure costs one attempt, never the reserved turn.
                    skipped[packet.ticket.slot] = true;
                    const auto code = framed.status().code();
                    route_failed = code != StatusCode::would_block && code != StatusCode::no_memory
                                   && code != StatusCode::no_space && code != StatusCode::overflow;
                }
                if (auto committed = tcp.endpoints().complete(packet.ticket, bool(framed), now, route_failed);
                    !committed)
                {
                    return retire(tcp, waits, committed);
                }
                return true;
            }
            auto copied = transport.try_transmit({outgoing_.data(), framed.value()});
            auto committed = tcp.endpoints().complete(packet.ticket, bool(copied), now);
            if (!committed)
            {
                return retire(tcp, waits, committed);
            }
            if (!copied)
            {
                if (copied.code() == StatusCode::would_block)
                {
                    credit_ = 0;
                    return false;
                }
                return retire(tcp, waits, copied);
            }
            --credit_;
            add(submitted_);
            return true;
        };
        // Reserve control slots for due solicitations before queuing RX replies.
        if (auto timed = nic->tick(now, false); !timed)
        {
            return retire(tcp, waits, timed);
        }
        const usize receive_budget = pass.device ? budget : 0;
        usize frames = 0;
        for (; frames < receive_budget; ++frames)
        {
            auto received = transport.receive(incoming_);
            if (!received)
            {
                if (received.status().code() == StatusCode::not_found
                    || received.status().code() == StatusCode::would_block)
                {
                    break;
                }
                return retire(tcp, waits, received.status());
            }
            if (!received.value() || received.value() > incoming_.size())
            {
                return retire(tcp, waits, Status::io_error("Ethernet copied RX length is invalid"));
            }
            add(received_);
            const auto mtu = nic->ipv6_mtu();
            const auto packet = nic->receive(wire::Bytes{incoming_.data(), received.value()}, now);
            // A router advertisement can change the MTU before the next frame.
            if (mtu != nic->ipv6_mtu())
            {
                if (auto status = sync_mtu(); !status)
                {
                    return status;
                }
            }
            if (packet.family == Delivery::control)
            {
                continue;
            }
            if (packet.family != Delivery::ipv4 && packet.family != Delivery::ipv6)
            {
                add(dropped_);
                continue;
            }
            // The local route has no Ethernet peer.
            if (packet.family == Delivery::ipv4
                && (wire::byte(packet.packet, 12) == 127 || wire::byte(packet.packet, 16) == 127))
            {
                add(dropped_);
                continue;
            }
            if (packet.protocol == wire::protocol_icmp || packet.protocol == wire::protocol_icmpv6)
            {
                // Errors sent to a broadcast or multicast address are ignored (Linux icmp_rcv).
                const bool taken =
                    !packet.multicast
                    && (packet.family == Delivery::ipv4
                            ? icmp_error<wire::Ipv4Family>(tcp, udp, packet.message, now, packet.v4.source)
                            : icmp_error<wire::Ipv6Family>(tcp, udp, packet.message, now, packet.v6.source));
                add(taken ? icmp_errors_ : dropped_);
                continue;
            }
            if (packet.protocol == wire::protocol_tcp)
            {
                auto accepted = packet.family == Delivery::ipv4
                                    ? tcp.endpoints().ingest_ip<wire::Ipv4Family>(packet.packet, packet.v4, now, iss)
                                    : tcp.endpoints().ingest_ip<wire::Ipv6Family>(packet.packet, packet.v6, now, iss);
                if (!accepted || accepted.value().dropped)
                {
                    add(dropped_);
                }
                else
                {
                    add(tcp_received_);
                }
                // Leave one turn for controls, held frames and round-robin TCP.
                if (accepted && accepted.value().reply && remaining > 1 && credit_ > 1)
                {
                    if (auto sent = transmit(accepted.value().reply); !sent)
                    {
                        return sent.status();
                    }
                }
                continue;
            }
            if (packet.protocol != wire::protocol_udp)
            {
                add(dropped_);
                continue;
            }
            auto accepted = packet.family == Delivery::ipv4 ? udp.deliver_ip<wire::Ipv4Family>(packet.v4)
                                                            : udp.deliver_ip<wire::Ipv6Family>(packet.v6);
            if (!accepted)
            {
                if (!udp.status())
                {
                    return retire(tcp, waits, udp.status());
                }
                add(dropped_);
                continue;
            }
            if (accepted.value().kind == NativeUdpFrameKind::udp_queued)
            {
                add(udp_received_);
            }
            else
            {
                if (accepted.value().kind == NativeUdpFrameKind::unbound)
                {
                    nic->unreachable_checked(packet);
                }
                add(dropped_);
            }
        }
        // A timely conflict can still be behind the last frame in this batch.
        if (pass.device && frames < budget)
        {
            nic->finish_receive();
        }
        backlog_ = (pass.device && frames == budget) || nic->dad_needs_rx();
        if (auto drained = tcp.drain_closes(); !drained)
        {
            return retire(tcp, waits, drained);
        }
        // Interface frames (replies, solicitations) first, then packets whose
        // neighbour resolved, then TCP segments.
        Status failure{};
        for (usize i = 0; i < budget && credit_ && nic->control(); ++i)
        {
            auto copied = transport.try_transmit(*nic->control());
            if (!copied)
            {
                if (copied.code() == StatusCode::would_block)
                {
                    credit_ = 0;
                    break;
                }
                return retire(tcp, waits, copied);
            }
            nic->pop_control(true);
            --credit_;
            add(submitted_);
        }
        if (credit_)
        {
            nic->flush(
                [&](wire::Bytes frame)
                {
                    if (!credit_ || !failure.ok())
                    {
                        return false;
                    }
                    auto copied = transport.try_transmit(frame);
                    if (!copied)
                    {
                        if (copied.code() == StatusCode::would_block)
                        {
                            credit_ = 0;
                        }
                        else
                        {
                            failure = copied;
                        }
                        return false;
                    }
                    --credit_;
                    add(submitted_);
                    return true;
                }
            );
        }
        if (!failure)
        {
            return retire(tcp, waits, failure);
        }
        while (remaining && credit_)
        {
            auto sent = transmit({});
            if (!sent)
            {
                return sent.status();
            }
            if (!sent.value())
            {
                break;
            }
        }
        controls_ = nic->control_pending();
        dropped_control_ = nic->stats().control_dropped;
        const auto source = pass.transmit_backlog ? sched::WakeSource::poll : sched::WakeSource::thread;
        return waits.poll(pass.device ? pass.source : source);
    }

private:
    static void add(u64& count)
    {
        if (count != ~u64{0})
        {
            ++count;
        }
    }

    // Routes an ICMP error to the transport endpoint of the packet it quotes.
    template <wire::AddressFamily Family>
    static bool icmp_error(
        NativeTcpStreamService& tcp,
        NativeUdpService& udp,
        const wire::Icmp& message,
        u64 now,
        IpAddress offender
    )
    {
        if (message.message.empty() || !wire::icmp_error<Family>(message.type))
        {
            return false;
        }
        const auto error = wire::classify_icmp_error<Family>(message);
        auto quote = wire::icmp_quote<Family>(message);
        if (error.kind == wire::IcmpErrorKind::none || !quote)
        {
            return false;
        }
        const auto& q = quote.value();
        if (IpAddress{q.source}.loopback() || IpAddress{q.destination}.loopback())
        {
            return false;
        }
        if (q.protocol == wire::protocol_tcp)
        {
            auto taken =
                tcp.endpoints()
                    .icmp_error({q.source, q.source_port}, {q.destination, q.destination_port}, error, q.sequence, now);
            return taken && taken.value();
        }
        return udp.quoted_error<Family>(message, q, error, offender);
    }

    std::array<std::byte, 1514> incoming_{}, outgoing_{};
    usize controls_{}, credit_{};
    u64 credit_returns_{};
    u64 received_{}, tcp_received_{}, udp_received_{}, submitted_{}, dropped_{}, dropped_control_{}, icmp_errors_{};
    bool retired_{}, backlog_{};
    StatusCode cause_{StatusCode::ok};
};
} // namespace ok::net

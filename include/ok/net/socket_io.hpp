#pragma once

#include "ok/arch/bytes.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/net/tcp_endpoints.hpp"

namespace ok::net
{
// The admission keeps routes, reverse links and handles stable. An empty
// result hands control back before copying or consuming a single byte.
class SocketIo final
{
    using Owner = smp::ServingGate<smp::LockRank::socket>;
    using Publish = smp::ServingGate<smp::LockRank::net_publish>;

    struct alignas(64) Row
    {
        Owner lock;
    };

    static inline constinit std::array<Row, 160> pairs_{};
    static inline constinit std::array<Row, NativeUdpService::socket_capacity> receivers_{};
    static inline constinit Publish datagrams_{}, endpoints_{};

public:
    template <class Copy>
    static std::optional<Result<usize>> send(
        const SocketAdmission&,
        NativeUdpService& service,
        u32 handle,
        const IpAddress& destination,
        u16 port,
        std::span<std::byte> bytes,
        Copy copy,
        u32* wake = nullptr
    )
    {
        const auto* sender = service.find(handle);
        if (!sender || !sender->bound || sender->write_shutdown || sender->refused || !port || !destination.loopback()
            || (sender->options.bound_device && !sender->options.loop_device) || sender->mtu
            || sender->family != destination.family || bytes.size() > NativeUdpService::datagram_capacity)
        {
            return {};
        }
        const auto source = service.local_source(sender->address, destination);
        if (!source)
        {
            return {};
        }
        const wire::Udp message{sender->port, port, true, bytes};
        const auto index = service.recipient(source.value(), destination, message);
        if (index == receivers_.size())
        {
            return {};
        }
        const Owner::Guard receiver(receivers_[index].lock);
        auto& socket = service.sockets_[index];
        if (!receiver.status() || socket.count || !service.local_move(socket))
        {
            return {};
        }
        if (auto status = copy(bytes); !status)
        {
            return status;
        }
        if (!socket.cached)
        {
            // Borrow one of this receiver's two guaranteed entries.
            const Publish::Guard publish(datagrams_);
            if (!publish.status())
            {
                return publish.status();
            }
            socket.queue[socket.head] =
                service.returned_ ? service.free_[--service.returned_] : static_cast<u8>(service.next_++);
        }
        auto& queued = service.messages_[socket.queue[socket.head]];
        queued.source = source.value();
        queued.source_port = sender->port;
        queued.destination = destination;
        queued.hops = 64;
        queued.size = bytes.size();
        bulk::copy(queued.bytes.data(), bytes.data(), bytes.size());
        socket.cached = false;
        if (wake)
        {
            *wake = (socket.generation << 8) | static_cast<u32>(index + 1);
        }
        else
        {
            socket.changed = true;
        }
        ++socket.moves;
        socket.count = 1;
        return bytes.size();
    }

    template <class Copy>
    static std::optional<Result<usize>> receive(
        const SocketAdmission&,
        NativeUdpService& service,
        u32 handle,
        usize size,
        Copy copy
    )
    {
        auto* socket = service.find(handle);
        if (!socket || socket->refused)
        {
            return {};
        }
        const Owner::Guard receiver(receivers_[socket - service.sockets_.data()].lock);
        if (!receiver.status() || socket->count != 1
            || service.messages_[socket->queue[socket->head]].size > NativeUdpService::datagram_capacity
            || !service.local_move(*socket))
        {
            return {};
        }
        const auto head = service.front(*socket);
        if (!head)
        {
            return {};
        }
        auto packet = head.value().payload;
        if (size < packet.size())
        {
            packet = packet.first(size);
        }
        const auto status = copy(packet);
        // A destructive recv consumes even when the copy faults.
        socket->cached = true;
        socket->count = 0;
        ++socket->moves;
        if (!status)
        {
            return status;
        }
        return packet.size();
    }

    template <bool Send, class Table, class Copy, class Wake = std::nullptr_t>
    static std::optional<Result<usize>> transfer(
        const SocketAdmission&,
        Table& table,
        tcp::Handle endpoint,
        usize count,
        Copy copy,
        Wake wake = nullptr
    )
    {
        auto* slot = table.connection(endpoint);
        if (!slot || !count || table.pending_ || !table.command())
        {
            return {};
        }
        const usize index = endpoint.slot;
        const auto reverse = slot->reverse;
        if (reverse && table.connections_[reverse - 1].reverse != index + 1)
        {
            return {};
        }
        const usize key = reverse && reverse <= index ? reverse - 1 : index;
        const Owner::Guard pair(pairs_[key % pairs_.size()].lock);
        if (!pair.status() || slot->closing || slot->sequence == table.limits_.readiness_max)
        {
            return {};
        }
        const auto state = table.transfer_state(endpoint);
        if (!state || state.value().terminal || state.value().state != tcp::State::established
            || state.value().error_pending
            || (Send
                && (state.value().write_shutdown || count > state.value().send_capacity - state.value().send_buffered))
            || (!Send && !state.value().receive_buffered))
        {
            return {};
        }

        // A queued FIN or reset must run before the next payload.
        if (state.value().local)
        {
            if (!reverse || table.connections_[reverse - 1].closing
                || table.work_[Table::leaves + index].local <= table.now_
                || table.work_[Table::leaves + reverse - 1].local <= table.now_)
            {
                return {};
            }
            const auto peer = table.transfer_state(table.connection_handle(reverse - 1));
            if (!peer || peer.value().terminal || peer.value().error_pending
                || peer.value().state != tcp::State::established || peer.value().write_shutdown)
            {
                return {};
            }
        }
        if (!table.direct_capacity(*slot, Send, count))
        {
            return {};
        }
        auto moved = slot->core->template transfer<Send>(count, 0, false, copy);
        if (!moved || !moved.value())
        {
            return moved;
        }
        // A sibling update reads this leaf but never changes it. Only a
        // different projection needs the shared path to the root.
        auto publish = [&](usize i)
        {
            const auto next = table.projected(i);
            const bool changed = next != table.work_[Table::leaves + i];
            if (changed)
            {
                const Publish::Guard guard(endpoints_);
                if (!guard.status())
                {
                    __builtin_trap();
                }
                table.schedule(i);
            }
            if constexpr (!std::is_same_v<Wake, std::nullptr_t>)
            {
                if (wake(table.connection_handle(i), changed || next.local <= table.now_))
                {
                    return;
                }
            }
            const auto bit = u32{1} << (i % 32);
            std::atomic_ref<u32> word(table.changes_[i / 32]);
            if (!(word.load(std::memory_order_relaxed) & bit))
            {
                if constexpr (smp::concurrent_locks)
                {
                    word.fetch_or(bit, std::memory_order_relaxed);
                }
                else
                {
                    word.store(word.load(std::memory_order_relaxed) | bit, std::memory_order_relaxed);
                }
                std::atomic_ref<bool>(table.changed_).store(true, std::memory_order_relaxed);
                smp::count_shared_writes(2);
            }
        };
        ++slot->sequence;
        if constexpr (Send)
        {
            auto& debt = table.local_transmits_[index];
            if (state.value().local && reverse && debt <= ~u32{} - 2
                && table.limits_.transmit_max - table.transmit_serial_ >= u64{~u32{}} * table.local_transmits_.size())
            {
                std::array<std::byte, Table::packet_capacity> scratch;
                u64 serial{};
                auto result = table.local_data(index, table.now_, scratch, serial, publish);
                if (serial)
                {
                    debt += static_cast<u32>(serial);
                    std::atomic_ref<bool> pending(table.local_pending_);
                    if (!pending.load(std::memory_order_relaxed))
                    {
                        pending.store(true, std::memory_order_relaxed);
                        smp::count_shared_writes();
                    }
                    if (!result)
                    {
                        return result.status();
                    }
                    return moved;
                }
            }
        }
        else
        {
            table.received_bytes(*slot, moved.value());
        }
        publish(index);
        return moved;
    }
};
} // namespace ok::net

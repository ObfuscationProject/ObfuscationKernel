#pragma once
#include <ok/memory/charges.hpp>
#include <ok/net/tcp_transport.hpp>

#include <bit>
#include <concepts>
#include <new>

namespace ok::net
{
class NativeTcpEthernetExecutor;
class SocketIo;
} // namespace ok::net

namespace ok::net::tcp
{
struct TableIdentity
{
    u64 value{};
};
enum class HandleKind : u8
{
    connection,
    listener
};

struct Handle
{
    u64 owner{}, generation{};
    u32 slot{};
    HandleKind kind{};
    bool operator==(const Handle&) const = default;
};

struct TransmitTicket
{
    u64 owner{}, generation{}, serial{}, core_token{};
    u32 slot{};
    bool operator==(const TransmitTicket&) const = default;
};

struct EndpointPacket
{
    usize length{};
    TransmitTicket ticket{};
};

struct AcceptTicket
{
    Handle listener{}, child{};
    u64 operation{}, queue_order{};
    bool operator==(const AcceptTicket&) const = default;
};

struct AcceptPreview
{
    AcceptTicket ticket{};
    Endpoint local{}, peer{};
};

struct EndpointLimits
{
    u64 generation_max{~u64{0}}, readiness_max{~u64{0}}, transmit_max{~u64{0}};
    u32 reference_max{65535};
    u64 accept_operation_max{~u64{0}};
};

struct Readiness
{
    static constexpr u8 read_interest = 1, write_interest = 2, connect_interest = 4, accept_interest = 8;
    Handle handle{};
    u64 sequence{};
    usize readable_bytes{}, writable_bytes{}, accept_count{};
    bool eof{}, error{}, connect_complete{}, terminal{};

    [[nodiscard]] bool readable() const
    {
        return readable_bytes || eof || error || accept_count;
    }

    [[nodiscard]] bool writable() const
    {
        return writable_bytes != 0;
    }

    [[nodiscard]] bool may_wait(Handle expected, u64 observed, u8 interests = read_interest | accept_interest) const
    {
        return handle == expected && sequence == observed && !(interests & ~u8{15}) && !terminal && !error
               && (!(interests & read_interest) || !(readable_bytes || eof))
               && (!(interests & write_interest) || !writable())
               && (!(interests & connect_interest) || !connect_complete)
               && (!(interests & accept_interest) || !accept_count);
    }
};

struct EndpointState
{
    Handle handle{};
    Endpoint local{}, peer{};
    Snapshot transport{};
    u32 references{};
    bool terminal{};
};

struct PoolState
{
    usize connections{}, listeners{}, unaccepted{}, retiring{};
    bool retired{}, prepared{};
    u64 monotonic_ms{};
    usize accept_holds{}, accept_listener_holds{};
};

struct IngressResult
{
    bool matched{}, allocated{}, dropped{};
    std::optional<usize> reply{};
};

template <typename Source>
concept IssSource = requires(Source& source, Endpoint local, Endpoint peer) {
    { source(local, peer) } -> std::same_as<Result<u32>>;
};

// Internal canonical-resource owner, never a second fd namespace. Registry
// identity must not be reused across table lifetimes. One executor serializes
// commands; no borrowed packet/user data, ISS source or device pointer is retained.
template <
    usize Connections = 8,
    usize Listeners = 4,
    usize Backlog = 4,
    usize SendBytes = 1024,
    usize ReceiveBytes = 1024,
    usize SegmentBytes = 536,
    usize Inline = Connections>
class EndpointTable final
{
    friend class net::SocketIo;
    static_assert(Connections > 0 && Connections <= 65535 && Listeners > 0 && Listeners <= 65535);
    static_assert(Backlog > 0 && Backlog <= Connections);
    static constexpr bool dynamic = Inline == 0;
    using Core = Connection<SendBytes, ReceiveBytes, SegmentBytes, NewReno, dynamic>;

public:
    static_assert(Inline <= Connections);
    static constexpr usize backlog_limit = Backlog;
    static constexpr usize user_connections = Connections > 128 ? 128 : Connections;
    static constexpr usize user_listeners = Listeners > 16 ? 16 : Listeners;
    static constexpr u64 retirement_ms = 240000, buffer_idle_ms = 10000;
    static constexpr usize connection_slots = Connections, listener_slots = Listeners;
    // Initial capacities before an explicit size or automatic growth.
    static constexpr usize send_bytes = SendBytes, receive_bytes = ReceiveBytes;
    // An IPv6 header, a SYN's options and one segment.
    static constexpr usize packet_capacity = 40 + 60 + SegmentBytes;

    explicit EndpointTable(TableIdentity identity, EndpointLimits limits = {})
        : identity_{identity.value}
        , limits_{limits}
    {
        if (!identity_ || !limits.generation_max || !limits.readiness_max || !limits.transmit_max
            || !limits.reference_max || !limits.accept_operation_max)
        {
            retired_ = true;
        }
    }

    // Small tables need no allocator. Bind the kernel object allocator at boot
    // for overflow. The allocator must outlive the table.
    template <class Allocator>
    Status attach_storage(Allocator& allocator)
    {
        return storage_.attach(allocator);
    }

    EndpointTable(const EndpointTable&) = delete;
    EndpointTable& operator=(const EndpointTable&) = delete;
    EndpointTable(EndpointTable&&) = delete;
    EndpointTable& operator=(EndpointTable&&) = delete;

    ~EndpointTable()
    {
        for (usize i = Inline; i < Connections; ++i)
        {
            if (connections_[i].core)
            {
                release_core(connections_[i]);
            }
        }
    }

    [[nodiscard]] u64 now() const
    {
        return now_;
    }

    [[nodiscard]] u64 next_deadline(u64 ethernet_after = 0) const
    {
        if (changed_)
        {
            return 0;
        }
        if (retired_)
        {
            return never;
        }
        const auto& next = work_[1];
        return Core::min64(
            Core::min64(next.timer, next.local),
            next.ethernet > ethernet_after ? next.ethernet : ethernet_after
        );
    }

    [[nodiscard]] bool prepared() const
    {
        return pending_ || accept_holds_;
    }

    [[nodiscard]] PoolState pools() const
    {
        PoolState out{};
        out.retired = retired_;
        out.prepared = pending_;
        out.monotonic_ms = now_;
        for (const auto& slot : connections_)
        {
            if (slot.used)
            {
                ++out.connections;
                if (slot.parent)
                {
                    ++out.unaccepted;
                }
                if (slot.closing)
                {
                    ++out.retiring;
                }
                out.accept_holds += slot.accept_operation != 0;
            }
        }
        for (const auto& slot : listeners_)
        {
            if (slot.used)
            {
                ++out.listeners;
            }
            out.accept_listener_holds += slot.accept_holds;
        }
        out.prepared = out.prepared || out.accept_holds;
        return out;
    }

    [[nodiscard]] Status status() const
    {
        return retired_ ? Status::io_error("TCP endpoint table is retired") : Status::success();
    }

    [[nodiscard]] Result<bool> local_reserved(Endpoint local) const
    {
        return reserved_for_bind(local, 0, false);
    }

    [[nodiscard]] Result<bool> reserved_for_bind(Endpoint local, u32 uid, bool reuse, bool dual = false) const
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        // Protocol ownership outlives application references, including
        // selected packets, unaccepted children and full TIME_WAIT.
        for (const auto& slot : connections_)
        {
            if (slot.used && slot.core->local().overlaps(local, false, dual)
                && !(reuse && slot.reuse_port && slot.uid == uid))
            {
                return true;
            }
        }
        for (const auto& slot : listeners_)
        {
            if (slot.used && slot.local.overlaps(local, slot.dual, dual)
                && !(reuse && slot.reuse_port && slot.uid == uid))
            {
                return true;
            }
        }
        return false;
    }

    Result<Handle> listen(
        Endpoint local,
        usize backlog,
        u32 uid = 0,
        bool reuse = false,
        BufferSizes sizes = {},
        bool dual = false,
        u8 device = 0
    )
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        if ((!valid(local) && !(local.port && local.address.unspecified())) || !backlog || backlog > Backlog)
        {
            return Status::invalid_argument("invalid TCP listen endpoint/backlog");
        }
        usize owned{};
        for (const auto& slot : listeners_)
        {
            owned += (slot.used || slot.accept_holds) && slot.uid == uid;
            if (slot.used && slot.local.overlaps(local, slot.dual, dual)
                && !(reuse && slot.reuse_port && slot.uid == uid))
            {
                return Status::already_exists("TCP listener endpoint is reserved");
            }
        }
        if (owned >= user_listeners)
        {
            return Status::no_memory("TCP listener quota reached");
        }
        for (usize i = 0; i < Listeners; ++i)
        {
            auto& slot = listeners_[i];
            if (slot.used || slot.accept_holds || slot.exhausted)
            {
                continue;
            }
            if (slot.generation == limits_.generation_max)
            {
                slot.exhausted = true;
                continue;
            }
            ++slot.generation;
            slot.local = local;
            slot.backlog = backlog;
            slot.sizes = sizes;
            slot.reuse_port = reuse;
            slot.dual = dual;
            slot.device = device;
            slot.next_listener = 0;
            slot.uid = uid;
            slot.references = 1;
            slot.sequence = 1;
            slot.terminal = false;
            slot.used = true;
            return listener_handle(i);
        }
        return Status::no_memory("TCP listener pool is exhausted");
    }

    Status set_interface_mtu(u16 mtu, u16 ipv6_mtu)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        if (prepared())
        {
            return Status::busy("TCP endpoint ticket is outstanding");
        }
        if (mtu < 576 || mtu > 1500 || (ipv6_mtu && (ipv6_mtu < 1280 || ipv6_mtu > mtu)))
        {
            return Status::invalid_argument("invalid TCP interface MTU");
        }
        if (mtu_ == mtu && ipv6_mtu_ == ipv6_mtu)
        {
            return {};
        }
        mtu_ = mtu;
        ipv6_mtu_ = ipv6_mtu;
        for (auto& slot : connections_)
        {
            if (slot.used && !slot.terminal && !slot.core->local().address.loopback())
            {
                const auto local = slot.core->local();
                const auto before = slot.core->window();
                slot.core->update_mss(Core::payload_limit(local, interface_mtu(local)));
                if (slot.core->window() != before)
                {
                    bump(slot);
                }
                schedule(static_cast<usize>(&slot - connections_.data()));
            }
        }
        return {};
    }

    Result<Handle> connect(
        Endpoint local,
        Endpoint peer,
        u32 iss,
        u64 now,
        u32 uid = 0,
        BufferSizes sizes = {},
        bool reuse = false
    )
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        if (!valid(local) || !valid(peer) || local.address.loopback() != peer.address.loopback())
        {
            return Status::invalid_argument("invalid TCP connection endpoints");
        }
        if (tuple(local, peer))
        {
            return Status::already_exists("TCP four-tuple is reserved");
        }
        auto selected = vacant(uid);
        if (!selected)
        {
            return selected.status();
        }
        const usize i = selected.value();
        if (auto status = acquire_with_reclaim(i, uid, sizes, false); !status)
        {
            return status;
        }
        auto& slot = connections_[i];
        auto opened = slot.core->active_open(local, peer, iss, now, interface_mtu(local));
        if (!opened)
        {
            release_core(slot);
            return opened;
        }
        allocate(slot);
        slot.reuse_port = reuse;
        now_ = now;
        return connection_handle(i);
    }

    void configure_output(Handle handle, bool cork, bool quick, u32 timeout, KeepAlive keep, bool flush)
    {
        if (auto* slot = connection(handle))
        {
            slot->core->configure_output(cork, quick, timeout, keep, flush);
            schedule(handle.slot);
        }
    }

    Status set_buffer(Handle handle, bool send, u32 size)
    requires dynamic
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        size = buffer_size(size);
        if (auto* parent = listener(handle))
        {
            (send ? parent->sizes.send : parent->sizes.receive) = size;
            return {};
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (selected(handle.slot) || !ensure_connection(handle.slot))
        {
            return Status::busy("TCP buffer is in use");
        }
        if (auto s = resize(*slot, send, size, Resize::pin); !s)
        {
            return s;
        }
        (send ? slot->sizes.send : slot->sizes.receive) = size;
        (send ? slot->trim_send : slot->trim_receive) = 0;
        bump(*slot);
        schedule(handle.slot);
        return {};
    }

    Status retain(Handle handle)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        if (handle.kind == HandleKind::listener)
        {
            auto* slot = listener(handle);
            if (!slot)
            {
                return stale();
            }
            if (slot->references == limits_.reference_max)
            {
                return Status::overflow("TCP listener reference limit");
            }
            ++slot->references;
        }
        else
        {
            auto* slot = connection(handle);
            if (!slot)
            {
                return stale();
            }
            if (slot->references == limits_.reference_max)
            {
                return Status::overflow("TCP endpoint reference limit");
            }
            ++slot->references;
        }
        return Status::success();
    }

    Status release(Handle handle, u64 now)
    {
        if (callback_)
        {
            return Status::busy("TCP endpoint callback is active");
        }
        if (now < now_)
        {
            return Status::invalid_argument("TCP endpoint clock moved backward");
        }
        if (handle.kind == HandleKind::listener)
        {
            auto* slot = listener(handle);
            if (!slot)
            {
                return stale();
            }
            if (--slot->references)
            {
                now_ = now;
                return Status::success();
            }
            close_listener(handle.slot, now);
        }
        else
        {
            auto* slot = connection(handle);
            if (!slot)
            {
                return stale();
            }
            if (--slot->references)
            {
                now_ = now;
                return Status::success();
            }
            slot->closing = true;
            slot->retire_deadline = deadline(now, retirement_ms);
            settle(handle.slot, now);
        }
        now_ = now;
        return Status::success();
    }

    Status abort(Handle handle, u64 now)
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        slot->terminal = true;
        slot->abort_pending = true;
        bump(*slot);
        settle(handle.slot, now);
        now_ = now;
        return Status::success();
    }

    Result<Handle> accept(Handle handle)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        auto* owner = listener(handle);
        if (!owner)
        {
            return stale();
        }
        if (!ensure_listener(handle.slot))
        {
            return Status::io_error("TCP listener readiness is terminal");
        }
        usize chosen = Connections;
        u64 order = ~u64{0};
        for (usize i = 0; i < Connections; ++i)
        {
            auto& slot = connections_[i];
            if (slot.used && slot.parent && slot.parent_slot == handle.slot
                && slot.parent_generation == handle.generation && slot.queue_order && slot.queue_order <= order
                && !slot.terminal && !slot.accept_operation
                && (slot.core->state_ == State::established || slot.core->state_ == State::close_wait))
            {
                chosen = i;
                order = slot.queue_order;
            }
        }
        if (chosen == Connections)
        {
            return Status::would_block("TCP accept queue is empty");
        }
        auto& slot = connections_[chosen];
        slot.parent = false;
        slot.queue_order = 0;
        slot.references = 1;
        bump(*owner);
        bump(slot);
        return connection_handle(chosen);
    }

    Result<AcceptPreview> prepare_accept(Handle handle)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        auto* owner = listener(handle);
        if (!owner)
        {
            return stale();
        }
        if (owner->terminal || owner->sequence >= limits_.readiness_max)
        {
            return Status::io_error("TCP listener cannot reserve accept readiness");
        }
        if (accept_operation_serial_ == limits_.accept_operation_max || owner->accept_holds == ~usize{0})
        {
            return Status::overflow("TCP prepared accept operation limit");
        }
        usize chosen = Connections;
        u64 order = ~u64{0};
        for (usize i = 0; i < Connections; ++i)
        {
            const auto& slot = connections_[i];
            if (acceptable(slot, handle) && !slot.accept_operation && slot.queue_order <= order)
            {
                chosen = i;
                order = slot.queue_order;
            }
        }
        if (chosen == Connections)
        {
            return Status::would_block("TCP accept queue is empty");
        }
        auto& child = connections_[chosen];
        // Both completion increments remain fallible checks, before any edge
        // changes. Preparation itself changes listener accept readiness.
        if (owner->sequence >= limits_.readiness_max - 1 || child.sequence >= limits_.readiness_max)
        {
            return Status::overflow("TCP accept readiness increment is exhausted");
        }
        const auto operation = ++accept_operation_serial_;
        child.accept_operation = operation;
        child.accept_queue_order = order;
        ++owner->accept_holds;
        ++accept_holds_;
        ++owner->sequence;
        return AcceptPreview{
            {handle, connection_handle(chosen), operation, order},
            child.core->local(),
            child.core->peer()
        };
    }

    [[nodiscard]] Status validate_accept(AcceptTicket ticket) const
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        const auto* owner = listener(ticket.listener);
        const auto* child = accept_child(ticket);
        if (!owner || !child || !owner->accept_holds || !acceptable(*child, ticket.listener) || owner->terminal
            || child->queue_order != ticket.queue_order)
        {
            return Status::busy("TCP prepared accept authority is stale");
        }
        if (owner->sequence >= limits_.readiness_max || child->sequence >= limits_.readiness_max)
        {
            return Status::overflow("TCP accept commit readiness increment is exhausted");
        }
        return {};
    }

    Result<Handle> commit_accept(AcceptTicket ticket)
    {
        if (auto s = validate_accept(ticket); !s)
        {
            return s;
        }
        auto& owner = listeners_[ticket.listener.slot];
        auto& child = connections_[ticket.child.slot];
        // No allocation, retain, callback or other fallible transition follows.
        child.parent = false;
        child.queue_order = 0;
        child.references = 1;
        child.accept_operation = child.accept_queue_order = 0;
        --owner.accept_holds;
        --accept_holds_;
        ++owner.sequence;
        ++child.sequence;
        return ticket.child;
    }

    Status cancel_accept(AcceptTicket ticket)
    {
        if (callback_)
        {
            return Status::busy("TCP endpoint callback is active");
        }
        auto* child = accept_child(ticket);
        if (!child || ticket.listener.owner != identity_ || ticket.listener.kind != HandleKind::listener
            || ticket.listener.slot >= Listeners)
        {
            return Status::invalid_argument("foreign or stale TCP accept cancellation");
        }
        auto& owner = listeners_[ticket.listener.slot];
        if (owner.generation != ticket.listener.generation || !owner.accept_holds
            || child->parent_slot != ticket.listener.slot || child->parent_generation != ticket.listener.generation)
        {
            return Status::invalid_argument("TCP accept cancellation owner differs");
        }
        const bool queued = acceptable(*child, ticket.listener) && child->queue_order == ticket.queue_order;
        child->accept_operation = child->accept_queue_order = 0;
        --owner.accept_holds;
        --accept_holds_;
        if (queued && owner.used && !owner.terminal)
        {
            if (owner.sequence >= limits_.readiness_max)
            {
                close_listener(ticket.listener.slot, now_);
            }
            else
            {
                ++owner.sequence;
            }
        }
        settle(ticket.child.slot, now_);
        return {};
    }

    // Visits each handle whose readiness moved (sequence, terminal or
    // reclamation) since the previous call, once; readiness waiters are
    // re-evaluated only for these instead of on every pass.
    template <class Visit>
    requires requires(Visit& visit, Handle handle) { visit(handle); }
    usize take_changed(Visit&& visit)
    {
        usize count = 0;
        if (!changed_)
        {
            return 0;
        }
        changed_ = false;
        for (usize word = 0; word < changes_.size(); ++word)
        {
            u32 pending = changes_[word];
            for (usize bit = 0; pending; ++bit, pending >>= 1)
            {
                if (!(pending & 1u))
                {
                    continue;
                }
                const usize index = word * 32 + bit;
                changes_[word] &= ~(u32{1} << bit);
                visit(index < Connections ? connection_handle(index) : listener_handle(index - Connections));
                ++count;
            }
        }
        return count;
    }

    // Whether the slot at poll index `index` (connections first, then
    // listeners) has a readiness move take_changed has not visited yet: a wake
    // its channel is still owed (spec 4.10).
    [[nodiscard]] bool changed_index(usize index) const
    {
        return index < Connections + Listeners && (changes_[index / 32] & (u32{1} << (index % 32)));
    }

    [[nodiscard]] Result<Readiness> readiness(Handle handle) const
    {
        Readiness out{};
        out.handle = handle;
        if (handle.kind == HandleKind::listener)
        {
            const auto* slot = listener(handle);
            if (!slot)
            {
                return stale();
            }
            out.sequence = slot->sequence;
            out.terminal = out.error = slot->terminal || retired_;
            for (const auto& child : connections_)
            {
                if (child.used && child.parent && child.parent_slot == handle.slot
                    && child.parent_generation == handle.generation && child.queue_order && !child.terminal
                    && !child.accept_operation)
                {
                    ++out.accept_count;
                }
            }
        }
        else
        {
            const auto* slot = connection(handle);
            if (!slot)
            {
                return stale();
            }
            const auto& core = *slot->core;
            const auto s = observe(core);
            out.sequence = slot->sequence;
            out.readable_bytes = s.receive_buffered;
            out.eof = s.eof;
            out.terminal = slot->terminal || retired_;
            out.error = out.terminal || s.failure != Failure::none;
            out.connect_complete = s.state != State::syn_sent && s.state != State::syn_received;
            if (!out.error && !s.write_shutdown && !s.prepared
                && (s.state == State::established || s.state == State::close_wait))
            {
                out.writable_bytes = core.tx_.size() - s.send_buffered;
            }
        }
        return out;
    }

    [[nodiscard]] Result<EndpointState> state(Handle handle) const
    {
        const auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        return EndpointState{
            handle,
            slot->core->local(),
            slot->core->peer(),
            slot->core->snapshot(),
            slot->references,
            slot->terminal || retired_
        };
    }

    struct TransferState
    {
        State state{};
        usize send_capacity{}, send_buffered{}, receive_buffered{};
        u64 receive_consumed{};
        u32 receive_window{};
        bool terminal{}, local{}, eof{}, write_shutdown{}, error_pending{};
    };

    [[nodiscard]] Result<TransferState> transfer_state(Handle handle) const
    {
        const auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        const auto& core = *slot->core;
        return TransferState{
            core.state_,
            core.tx_.size(),
            core.tx_size_,
            core.rx_size_,
            core.receive_consumed_,
            core.window(),
            slot->terminal || retired_,
            core.local_.address.loopback(),
            core.eof_ || core.read_shutdown_,
            core.write_shutdown_,
            core.failure_ != Failure::none && !core.error_reported_
        };
    }

    template <bool Send, class Copy>
    requires requires(Core& core, Copy& copy) { core.template transfer<Send>(0, 0, false, copy); }
    Result<usize> transfer(Handle handle, usize size, usize offset, bool peek_only, Copy&& copy)
    {
        if (auto status = command(); !status)
        {
            return status;
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (!ensure_connection(handle.slot))
        {
            return Status::io_error("TCP endpoint readiness is terminal");
        }
        // A copied callback may revoke its caller, but cannot recycle this ring.
        callback_ = true;
        auto result = slot->core->template transfer<Send>(size, offset, peek_only, copy);
        callback_ = false;
        if (result && result.value() && !peek_only)
        {
            if constexpr (!Send)
            {
                received_bytes(*slot, result.value());
            }
            bump(*slot);
            schedule(handle.slot);
        }
        return result;
    }

    Result<usize> write(Handle handle, Bytes bytes)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        if (aliases(bytes))
        {
            return Status::invalid_argument("TCP endpoint write aliases owner table");
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (!ensure_connection(handle.slot))
        {
            return Status::io_error("TCP endpoint readiness is terminal");
        }
        auto result = slot->core->write(bytes);
        if (result && result.value())
        {
            bump(*slot);
            schedule(handle.slot);
        }
        return result;
    }

    [[nodiscard]] Result<usize> peek(Handle handle, std::span<std::byte> bytes, usize offset = 0) const
    {
        if (callback_)
        {
            return Status::busy("TCP endpoint callback is active");
        }
        if (retired_)
        {
            return Status::io_error("TCP endpoint table is retired");
        }
        if (aliases(Bytes{bytes.data(), bytes.size()}))
        {
            return Status::invalid_argument("TCP endpoint peek aliases owner table");
        }
        const auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (slot->terminal)
        {
            return Status::io_error("TCP endpoint readiness is terminal");
        }
        return slot->core->peek(bytes, offset);
    }

    Result<usize> read(Handle handle, std::span<std::byte> bytes)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        if (aliases(Bytes{bytes.data(), bytes.size()}))
        {
            return Status::invalid_argument("TCP endpoint read aliases owner table");
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (!ensure_connection(handle.slot))
        {
            return Status::io_error("TCP endpoint readiness is terminal");
        }
        auto result = slot->core->read(bytes);
        if (result && result.value())
        {
            received_bytes(*slot, result.value());
            bump(*slot);
            schedule(handle.slot);
        }
        return result;
    }

    Status shutdown_write(Handle handle)
    {
        return shutdown(handle, false);
    }

    Status shutdown(Handle handle, bool read)
    {
        return shutdown(handle, read, !read);
    }

    Status shutdown(Handle handle, bool read, bool write)
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (!ensure_connection(handle.slot))
        {
            return Status::io_error("TCP endpoint readiness is terminal");
        }
        const auto before = observe(*slot->core);
        auto result = slot->core->shutdown(read, write);
        if (result && before != observe(*slot->core))
        {
            bump(*slot);
            schedule(handle.slot);
        }
        return result;
    }

    // Takes the connection's pending failure once (Connection::take_error);
    // a listener has none.
    Result<Failure> take_error(Handle handle, bool soft = false)
    {
        if (handle.kind == HandleKind::listener)
        {
            if (!listener(handle))
            {
                return stale();
            }
            return Failure::none;
        }
        auto* slot = connection(handle);
        if (!slot)
        {
            return stale();
        }
        if (slot->core->plan_.active)
        {
            return Status::busy("complete prepared TCP packet before taking its error");
        }
        const auto before = observe(*slot->core);
        const Failure taken = slot->core->take_error(soft);
        if (before != observe(*slot->core))
        {
            bump(*slot);
            schedule(handle.slot);
        }
        return taken;
    }

    // An ICMP error quoting a segment of the connection local -> peer.
    // Returns whether a connection took it.
    Result<bool> icmp_error(Endpoint local, Endpoint peer, wire::IcmpErrorClass error, u32 quoted_sequence, u64 now)
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        auto* slot = tuple(local, peer);
        if (!slot)
        {
            return false;
        }
        const usize i = static_cast<usize>(slot - connections_.data());
        const auto before = observe(*slot->core);
        now_ = now;
        auto taken = slot->core->icmp_error(error, quoted_sequence, now);
        if (!taken)
        {
            return taken.status();
        }
        if (before != observe(*slot->core))
        {
            bump(*slot);
        }
        settle(i, now);
        return taken.value();
    }

    template <IssSource Source>
    Result<IngressResult> ingest(Bytes packet, u64 now, Source& source)
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        if (aliases(packet))
        {
            return Status::invalid_argument("TCP endpoint ingress aliases owner table");
        }
        if (wire::ip_version(packet) == 6)
        {
            auto ip = wire::ipv6(packet);
            return ip ? ingest_ip<wire::Ipv6Family>(packet, ip.value(), now, source)
                      : Result<IngressResult>{ip.status()};
        }
        auto ip = wire::ipv4(packet);
        return ip ? ingest_ip<wire::Ipv4Family>(packet, ip.value(), now, source) : Result<IngressResult>{ip.status()};
    }

private:
    friend class ::ok::net::NativeTcpEthernetExecutor;

    template <wire::AddressFamily Family, IssSource Source>
    Result<IngressResult> ingest_ip(Bytes packet, const typename Family::Packet& ip, u64 now, Source& source)
    {
        if (auto status = command_time(now); !status)
        {
            return status;
        }
        const auto parsed = wire::tcp<Family>(ip);
        if (!parsed)
        {
            return parsed.status();
        }
        return ingest_tcp(packet, ip.source, ip.destination, parsed.value(), now, source);
    }

    template <IssSource Source>
    Result<IngressResult> ingest_tcp(
        Bytes packet,
        IpAddress from,
        IpAddress to,
        const wire::Tcp& segment,
        u64 now,
        Source& source
    )
    {
        const auto& fields = segment.fields;
        const auto receive = [&](ConnectionSlot& slot) -> Result<Ingress>
        {
            auto& core = *slot.core;
            if (auto status = core.check_ingress(packet, now); !status)
            {
                return status;
            }
            return core.ingress(
                from,
                to,
                segment,
                now,
                [&](usize needed)
                {
                    if constexpr (dynamic)
                    {
                        if (core.state_ == State::syn_received)
                        {
                            return with_reclaim(
                                       slot.uid,
                                       pair_bytes(slot.sizes, false) - core.tx_.size() - core.rx_.size(),
                                       [&] { return promote(slot); }
                            ).ok();
                        }
                        return restore_receive(slot, needed);
                    }
                    return true;
                }
            );
        };
        const Endpoint local{to, fields.destination_port}, peer{from, fields.source_port};
        if (!valid(local) || !valid(peer) || local.address.loopback() != peer.address.loopback())
        {
            return IngressResult{false, false, true};
        }
        if (auto* slot = tuple(local, peer))
        {
            const usize i = static_cast<usize>(slot - connections_.data());
            if (!ensure_connection(i))
            {
                return IngressResult{true, false, true};
            }
            const auto before = observe(*slot->core);
            now_ = now;
            auto received = receive(*slot);
            if (!received)
            {
                return received.status();
            }
            acknowledged_bytes(*slot, before.send_buffered);
            if (before != observe(*slot->core))
            {
                bump(*slot);
            }
            settle(i, now);
            IngressResult result{true, false, received.value() == Ingress::ignored};
            if (slot->used && slot->core->pending_ack_)
            {
                result.reply = i;
            }
            return result;
        }
        usize first = Listeners;
        for (usize i = 0; i < Listeners; ++i)
        {
            if (listeners_[i].used && listeners_[i].references && !listeners_[i].terminal
                && listeners_[i].accepts(local))
            {
                // Prefer a specific address, then rotate new tuples within that group.
                if (first == Listeners
                    || (listeners_[first].local.address.unspecified() && !listeners_[i].local.address.unspecified()))
                {
                    first = i;
                }
            }
        }
        if (first == Listeners || !(fields.flags & tcp_syn) || (fields.flags & (tcp_ack | tcp_rst | tcp_fin)))
        {
            return IngressResult{false, false, true};
        }
        usize owner = Listeners;
        for (usize offset = 0; offset < Listeners; ++offset)
        {
            const usize i = (listeners_[first].next_listener + offset) % Listeners;
            const auto& candidate = listeners_[i];
            if (candidate.used && candidate.references && !candidate.terminal
                && candidate.local == listeners_[first].local && candidate.accepts(local)
                && children(i) < candidate.backlog)
            {
                owner = i;
                break;
            }
        }
        if (owner == Listeners || !ensure_listener(owner))
        {
            return IngressResult{true, false, true};
        }
        auto& listener_slot = listeners_[owner];
        auto available = vacant(listener_slot.uid);
        if (!available)
        {
            return IngressResult{true, false, true};
        }
        callback_ = true;
        auto iss = source(local, peer);
        callback_ = false;
        if (!iss)
        {
            return iss.status();
        }
        now_ = now;
        const auto index = available.value();
        if (auto status = acquire_with_reclaim(index, listener_slot.uid, listener_slot.sizes, true); !status)
        {
            return IngressResult{true, false, true};
        }
        auto& slot = connections_[index];
        auto opened = slot.core->passive_open(local, iss.value(), now, interface_mtu(local));
        if (!opened)
        {
            release_core(slot);
            return opened;
        }
        auto received = receive(slot);
        if (!received || slot.core->state_ != State::syn_received)
        {
            static_cast<void>(slot.core->abort());
            release_core(slot);
            return received ? Result<IngressResult>{IngressResult{true, false, true}}
                            : Result<IngressResult>{received.status()};
        }
        allocate(slot);
        if (local.address.loopback())
        {
            if (auto* client = tuple(peer, local); client && client != &slot)
            {
                client->reverse = static_cast<u16>(available.value() + 1);
                slot.reverse = static_cast<u16>(client - connections_.data() + 1);
            }
        }
        slot.references = 0;
        listeners_[first].next_listener = owner + 1;
        slot.reuse_port = listener_slot.reuse_port;
        slot.parent = true;
        slot.parent_slot = owner;
        slot.parent_generation = listener_slot.generation;
        bump(listener_slot);
        now_ = now;
        return IngressResult{true, true, false};
    }

public:
    Status tick(u64 now)
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        now_ = now;
        if (timed_ && *timed_ == now)
        {
            return {};
        }
        if (!pending_)
        {
            timed_ = now;
        }
        const auto timer = [](const Work& work) { return work.timer; };
        for (usize i = first_due(0, now, timer); i < Connections; i = first_due(i + 1, now, timer))
        {
#ifdef OK_NET_POINT
            OK_NET_POINT(scans, 1);
#endif
            auto& slot = connections_[i];
            if (selected(i))
            {
                continue;
            }
            const auto before = observe(*slot.core);
            if (slot.closing && now >= slot.retire_deadline && before.state != State::time_wait)
            {
                slot.abort_pending = true;
            }
            if (!slot.terminal)
            {
                static_cast<void>(slot.core->tick(now));
            }
            if (before != observe(*slot.core))
            {
                bump(slot);
            }
            settle(i, now);
        }
        return Status::success();
    }

    // A full pass leaves work for the poller. Both directions share the budget.
    template <IssSource Source>
    Status loopback(u64 now, Source& iss)
    {
        if (!local_count_)
        {
            return {};
        }
        if (pending_)
        {
            return Status::busy("TCP endpoint ticket is outstanding");
        }
        if (auto status = tick(now); !status)
        {
            return status;
        }
        std::array<std::byte, packet_capacity> packet;
        for (usize n = 0; n < 32; ++n)
        {
            if (work_[1].local == never || work_[1].local > now)
            {
                break;
            }
            if (n + 1 < 32)
            {
                auto slot = output_slot(local_round_robin_, now, true);
                if (slot == Connections)
                {
                    slot = output_slot(0, now, true);
                }
                auto direct = local_data(slot, now, packet);
                if (!direct)
                {
                    return direct.status();
                }
                if (direct.value())
                {
                    ++n; // The reverse ACK also spends a packet.
                    continue;
                }
            }
            auto next = prepare_packet(packet, now, true, false);
            if (!next)
            {
                return next.status();
            }
            if (!next.value())
            {
                break;
            }
            const auto sent = *next.value();
            if (auto status = complete(sent.ticket, true, now); !status)
            {
                return status;
            }
            const auto bytes = Bytes{packet.data(), sent.length};
            IpAddress from, to;
            auto parse = [&]<class Family>(const auto& ip) -> Result<wire::Tcp>
            {
                if (!ip)
                {
                    return ip.status();
                }
                from = ip.value().source;
                to = ip.value().destination;
                return wire::tcp<Family>(ip.value());
            };
            auto segment = wire::ip_version(bytes) == 6
                               ? parse.template operator()<wire::Ipv6Family>(wire::ipv6(bytes))
                               : parse.template operator()<wire::Ipv4Family>(wire::ipv4(bytes));
            if (!segment)
            {
                return segment.status();
            }
            auto delivered = ingest_tcp(bytes, from, to, segment.value(), now, iss);
            if (!delivered)
            {
                return delivered.status();
            }
            if (delivered.value().matched)
            {
                // The final ACK may have just retired the peer of a local TIME_WAIT.
                if (connections_[sent.ticket.slot].closing)
                {
                    settle(sent.ticket.slot, now);
                }
                continue;
            }

            // The orphan may already have expired or yielded its slot.
            // A full backlog matched its listener and still retransmits.
            const auto fields = segment.value().fields;
            if (fields.flags & tcp_rst)
            {
                continue;
            }
            TcpFields reset{fields.destination_port, fields.source_port};
            if ((fields.flags & tcp_ack) && !segment.value().payload.empty())
            {
                reset.sequence = fields.acknowledgment;
                reset.flags = tcp_rst;
            }
            else if ((fields.flags & (tcp_syn | tcp_ack)) == tcp_syn)
            {
                reset.acknowledgment = fields.sequence + 1;
                reset.flags = tcp_rst | tcp_ack;
            }
            else
            {
                continue;
            }
            auto reply = to.v6()
                             ? wire::build_tcp<wire::Ipv6Family>(packet, to.ipv6(), from.ipv6(), 0, 64, reset, {}, {})
                             : wire::build_tcp(packet, to.ipv4(), from.ipv4(), 0, 64, reset, {}, {});
            if (!reply)
            {
                return reply.status();
            }
            auto received = ingest(Bytes{packet.data(), reply.value()}, now, iss);
            if (!received)
            {
                return received.status();
            }
        }
        return {};
    }

    Result<std::optional<EndpointPacket>> prepare(std::span<std::byte> output, u64 now, std::optional<bool> local = {})
    {
        return prepare_packet(output, now, local, true);
    }

private:
    Result<std::optional<EndpointPacket>> prepare_packet(
        std::span<std::byte> output,
        u64 now,
        std::optional<bool> local,
        bool advance_timers,
        std::optional<usize> reply = {},
        std::span<const bool> skipped = {}
    )
    {
        if (auto s = command_time(now); !s)
        {
            return s;
        }
        if (pending_)
        {
            return Status::busy("TCP endpoint ticket is outstanding");
        }
        if (aliases(Bytes{output.data(), output.size()}))
        {
            return Status::invalid_argument("TCP endpoint packet output aliases owner table");
        }
        fold_local_transmits();
        if (transmit_serial_ == limits_.transmit_max)
        {
            static_cast<void>(retire());
            return Status::overflow("TCP endpoint transmit serial exhausted");
        }
        if (advance_timers)
        {
            if (auto status = tick(now); !status)
            {
                return status;
            }
        }
        if (!connection_count_ || (local && !*local && local_count_ == connection_count_))
        {
            return std::optional<EndpointPacket>{};
        }
        auto& cursor = local.value_or(false) ? local_round_robin_ : round_robin_;
        usize start = cursor;
        bool wrapped = false;
        for (;;)
        {
            usize i = reply ? *reply : output_slot(start, now, local);
            if (i == Connections && cursor && !wrapped && !reply)
            {
                i = output_slot(0, now, local);
                wrapped = true;
            }
            if (i >= Connections || (wrapped && i >= cursor))
            {
                break;
            }
#ifdef OK_NET_POINT
            OK_NET_POINT(scans, 1);
#endif
            auto& slot = connections_[i];
            start = i + 1;
            if ((!skipped.empty() && skipped[i]) || !slot.used || slot.terminal
                || (local && slot.core->peer().address.loopback() != *local) || !ensure_connection(i))
            {
                if (reply)
                {
                    break;
                }
                continue;
            }
            auto prepared = slot.core->prepare(output, now);
            // A zero-window attempt can start persist without emitting bytes.
            schedule(i);
            if (!prepared)
            {
                return prepared.status();
            }
            if (!prepared.value())
            {
                if (reply)
                {
                    break;
                }
                continue;
            }
            ticket_ = {identity_, slot.generation, ++transmit_serial_, prepared.value()->token, static_cast<u32>(i)};
            pending_ = true;
            if (!reply)
            {
                cursor = static_cast<u16>((i + 1) % Connections);
            }
            bump(slot); // Prepared always changes writability.
            return std::optional<EndpointPacket>{EndpointPacket{prepared.value()->length, ticket_}};
        }
        return std::optional<EndpointPacket>{};
    }

public:
    Status complete(TransmitTicket ticket, bool accepted, u64 now, bool route_failed = false)
    {
        if (callback_)
        {
            return Status::busy("TCP endpoint callback is active");
        }
        if (!pending_ || ticket != ticket_)
        {
            return Status::invalid_argument("stale TCP endpoint completion ticket");
        }
        if (now < now_)
        {
            return Status::invalid_argument("TCP endpoint clock moved backward");
        }
        auto& slot = connections_[ticket.slot];
        auto result = slot.core->complete_transmit(ticket.core_token, accepted, now, route_failed);
        if (!result)
        {
            return result;
        }
        pending_ = false;
        ticket_ = {};
        now_ = now;
        bump(slot);
        settle(ticket.slot, now);
        return Status::success();
    }

    Status retire()
    {
        if (callback_)
        {
            return Status::busy("TCP endpoint callback is active");
        }
        if (pending_)
        {
            auto& slot = connections_[ticket_.slot];
            auto result = slot.core->complete_transmit(ticket_.core_token, false, now_);
            if (!result)
            {
                return result;
            }
            pending_ = false;
            ticket_ = {};
        }
        retired_ = true;
        for (auto& owner : listeners_)
        {
            owner.used = false;
            owner.references = 0;
            mark_changed(Connections + static_cast<usize>(&owner - listeners_.data()));
        }
        for (auto& slot : connections_)
        {
            if (slot.used)
            {
                slot.terminal = true;
                slot.parent = false;
                slot.queue_order = 0;
                mark_changed(static_cast<usize>(&slot - connections_.data()));
                static_cast<void>(slot.core->abort());
                if (!slot.references)
                {
                    reclaim(slot);
                }
            }
        }
        return Status::success();
    }

private:
    struct ConnectionSlot
    {
        Core* core{};
        BufferOwner* owner{};
        BufferSizes sizes{};
        usize drained{};
        u64 interval{}, retry_send{}, retry_receive{}, trim_send{}, trim_receive{};
        u32 uid{};
        u64 generation{}, sequence{}, parent_generation{}, queue_order{}, retire_deadline{};
        u64 accept_operation{}, accept_queue_order{};
        u32 references{};
        usize parent_slot{};
        u16 reverse{}; // One-based hint, checked against the full reverse tuple.
        bool used{}, exhausted{}, terminal{}, parent{}, closing{}, abort_pending{}, reuse_port{};
    };

    struct ListenerSlot
    {
        Endpoint local{};
        u64 generation{}, sequence{};
        usize backlog{}, accept_holds{}, next_listener{};
        BufferSizes sizes{};
        u32 references{}, uid{};
        bool used{}, exhausted{}, terminal{}, reuse_port{}, dual{};
        u8 device{};

        bool accepts(Endpoint destination) const
        {
            return (!device || device == (destination.address.loopback() ? 2 : 1)) && local.overlaps(destination, dual);
        }
    };

    // Output credit can postpone Ethernet, never a local packet or timer.
    static constexpr u64 never = ~u64{0};
    static constexpr usize leaves = std::bit_ceil(Connections);

    struct Work
    {
        u64 timer{never}, local{never}, ethernet{never};
        bool operator==(const Work&) const = default;
    };

    Work projected(usize i) const
    {
        const auto& slot = connections_[i];
        Work next;
        if (slot.used && !slot.terminal)
        {
            const auto& core = *slot.core;
            next.timer = core.timer_deadline();
            if (slot.closing && core.state_ != State::time_wait)
            {
                next.timer = Core::min64(next.timer, slot.retire_deadline);
            }
            if constexpr (dynamic)
            {
                for (const u64 trim : {slot.trim_send, slot.trim_receive})
                {
                    next.timer = trim ? Core::min64(next.timer, trim) : next.timer;
                }
            }
            (core.peer_.address.loopback() ? next.local : next.ethernet) = core.output_deadline();
        }
        return next;
    }

    void schedule(usize i)
    {
        auto next = projected(i);
        for (usize node = leaves + i; work_[node] != next;)
        {
            work_[node] = next;
            if (node == 1)
            {
                return;
            }
            const auto& sibling = work_[node ^ 1];
            next = {
                Core::min64(next.timer, sibling.timer),
                Core::min64(next.local, sibling.local),
                Core::min64(next.ethernet, sibling.ethernet)
            };
            node /= 2;
        }
    }

    // Locate the first due leaf at or beyond start, skipping idle subtrees.
    template <class Deadline>
    [[nodiscard]] usize first_due(usize start, u64 now, Deadline deadline) const
    {
        const auto due = [&](usize node)
        {
            const auto time = deadline(work_[node]);
            return time != never && time <= now;
        };
        if (start >= Connections || !due(1))
        {
            return Connections;
        }
        usize node = start ? leaves + start : 1;
        while (!due(node))
        {
            while (node & 1)
            {
                node /= 2;
            }
            if (!node)
            {
                return Connections;
            }
            ++node;
        }
        while (node < leaves)
        {
            node *= 2;
            node += !due(node);
        }
        return node - leaves;
    }

    [[nodiscard]] usize output_slot(usize start, u64 now, std::optional<bool> local) const
    {
        return first_due(
            start,
            now,
            [&](const Work& next)
            { return local ? (*local ? next.local : next.ethernet) : Core::min64(next.local, next.ethernet); }
        );
    }

    // Only an idle, synchronized pair can complete both directions without
    // a wire image. Control and recovery use normal output.
    Result<bool> local_data(usize index, u64 now, std::span<std::byte> scratch)
    {
        fold_local_transmits();
        return local_data(
            index,
            now,
            scratch,
            transmit_serial_,
            [&](usize i)
            {
                mark_changed(i);
                schedule(i);
                local_round_robin_ = static_cast<u16>((index + 1) % Connections);
            }
        );
    }

    template <class Publish>
    Result<bool> local_data(usize index, u64 now, std::span<std::byte> scratch, u64& serial, Publish publish)
    {
        if (index >= Connections)
        {
            return false;
        }
        auto& sender = connections_[index];
        if (!sender.reverse || limits_.transmit_max - serial < 2)
        {
            return false;
        }
        auto& receiver = connections_[sender.reverse - 1];
        const auto ready = [&](const ConnectionSlot& slot)
        {
            if (!slot.used || slot.terminal || slot.closing || limits_.readiness_max - slot.sequence < 3)
            {
                return false;
            }
            const auto& core = *slot.core;
            return core.state_ == State::established && core.next_token_ != never && !core.write_shutdown_
                   && !core.reset_pending_ && !core.pending_syn_ && !core.rtx_.active && !core.recovery_
                   && !core.retransmit_head_ && !core.ooo_count_ && !core.correction_ && !core.route_.deadline
                   && core.snd_una_ == core.snd_max_ && core.snd_nxt_ == core.snd_max_;
        };
        if (receiver.reverse != index + 1 || !ready(sender) || !ready(receiver))
        {
            return false;
        }
        auto& tx = *sender.core;
        auto& rx = *receiver.core;
        typename Core::Plan data{};
        if (rx.tx_size_ || tx.peer_ != rx.local_ || rx.peer_ != tx.local_ || tx.snd_nxt_ != rx.rcv_nxt_
            || rx.snd_nxt_ != tx.rcv_nxt_ || !tx.send_next(data) || data.kind != Core::Kind::data || data.offset
            || data.payload > rx.acceptable_window() || data.payload > rx.rx_.size() - rx.rx_size_)
        {
            return false;
        }

        // No callbacks or other table commands between submission and ingress.
        const auto send = [&](Core& from, Core& to, typename Core::Plan& plan, Bytes payload) -> Status
        {
            auto& fields = plan.fields;
            fields.source_port = from.local_.port;
            fields.destination_port = to.local_.port;
            fields.acknowledgment = from.rcv_nxt_;
            fields.window = static_cast<u16>(from.window() >> from.receive_shift_);
            ++serial;
            plan.token = ++from.next_token_;
            from.plan_ = plan;
            if (auto status = from.commit_transmit(true, now, false, true); !status)
            {
                return status;
            }
            // Only a payload that fits can bypass ordinary restoration.
            auto result = to.ingress(
                from.local_.address,
                to.local_.address,
                {fields, {}, payload},
                now,
                [](usize) { return !dynamic; }
            );
            return result ? Status{} : result.status();
        };
#ifdef OK_NET_POINT
        OK_NET_POINT(pairs, 1);
#endif
        const auto buffered = tx.tx_size_;
        const Bytes ring{tx.tx_};
        auto bytes = ring.subspan(tx.tx_head_);
        if (bytes.size() < data.payload)
        {
            bulk::copy(scratch.data(), bytes.data(), bytes.size());
            bulk::copy(scratch.data() + bytes.size(), ring.data(), data.payload - bytes.size());
            bytes = scratch;
        }
        auto status = send(tx, rx, data, bytes.first(data.payload));
        if (status && rx.pending_ack_)
        {
            typename Core::Plan ack{};
            ack.kind = Core::Kind::ack;
            ack.fields.flags = tcp_ack;
            ack.fields.sequence = rx.snd_nxt_;
            status = send(rx, tx, ack, {});
        }
        if (tx.snd_una_ != tx.snd_max_)
        {
            tx.arm(now);
        }
        acknowledged_bytes(sender, buffered);
        if constexpr (dynamic)
        {
            for (auto* slot : {&sender, &receiver})
            {
                slot->trim_send = slot->trim_receive = 0; // Both ends were just in use.
                idle_rings(*slot, now);
            }
        }
        // Each end prepared, completed and accepted one segment.
        sender.sequence += 3;
        receiver.sequence += 3;
        publish(index);
        publish(sender.reverse - 1);
        if (!status)
        {
            return status;
        }
        return true;
    }

    static Status stale()
    {
        return Status::not_found("stale or unowned TCP endpoint handle");
    }

    static bool valid(Endpoint ep)
    {
        return ep.port && ep.address.unicast();
    }

    static u64 deadline(u64 now, u64 delay)
    {
        return now > ~u64{0} - delay ? ~u64{0} : now + delay;
    }

    bool aliases(Bytes bytes) const
    {
        if (bytes.empty())
        {
            return false;
        }
        const uptr owner = reinterpret_cast<uptr>(this), source = reinterpret_cast<uptr>(bytes.data());
        return source >= owner ? source - owner < sizeof(*this) : owner - source < bytes.size();
    }

    u16 interface_mtu(Endpoint local) const
    {
        return local.address.v6() && ipv6_mtu_ ? ipv6_mtu_ : mtu_;
    }

    Status command() const
    {
        return callback_ ? Status::busy("TCP endpoint callback is active") : status();
    }

    Status command_time(u64 now) const
    {
        if (auto s = command(); !s)
        {
            return s;
        }
        return now < now_ ? Status::invalid_argument("TCP endpoint clock moved backward") : Status::success();
    }

    Handle connection_handle(usize i) const
    {
        return {identity_, connections_[i].generation, static_cast<u32>(i), HandleKind::connection};
    }

    Handle listener_handle(usize i) const
    {
        return {identity_, listeners_[i].generation, static_cast<u32>(i), HandleKind::listener};
    }

    ConnectionSlot* connection(Handle h)
    {
        if (h.owner != identity_ || h.kind != HandleKind::connection || h.slot >= Connections)
        {
            return nullptr;
        }
        auto& slot = connections_[h.slot];
        return slot.used && slot.references && slot.generation == h.generation ? &slot : nullptr;
    }

    const ConnectionSlot* connection(Handle h) const
    {
        return const_cast<EndpointTable*>(this)->connection(h);
    }

    ListenerSlot* listener(Handle h)
    {
        if (h.owner != identity_ || h.kind != HandleKind::listener || h.slot >= Listeners)
        {
            return nullptr;
        }
        auto& slot = listeners_[h.slot];
        return slot.used && slot.references && slot.generation == h.generation ? &slot : nullptr;
    }

    const ListenerSlot* listener(Handle h) const
    {
        return const_cast<EndpointTable*>(this)->listener(h);
    }

    static bool acceptable(const ConnectionSlot& slot, Handle parent)
    {
        if (!slot.used)
        {
            return false;
        }
        const auto state = slot.core->state_;
        return slot.used && slot.parent && slot.parent_slot == parent.slot
               && slot.parent_generation == parent.generation && slot.queue_order && !slot.terminal
               && (state == State::established || state == State::close_wait);
    }

    ConnectionSlot* accept_child(AcceptTicket ticket)
    {
        if (!ticket.operation || ticket.child.owner != identity_ || ticket.child.kind != HandleKind::connection
            || ticket.child.slot >= Connections)
        {
            return nullptr;
        }
        auto& slot = connections_[ticket.child.slot];
        return slot.used && slot.generation == ticket.child.generation && slot.accept_operation == ticket.operation
                       && slot.accept_queue_order == ticket.queue_order
                   ? &slot
                   : nullptr;
    }

    const ConnectionSlot* accept_child(AcceptTicket ticket) const
    {
        return const_cast<EndpointTable*>(this)->accept_child(ticket);
    }

    ConnectionSlot* tuple(Endpoint local, Endpoint peer)
    {
        for (auto& slot : connections_)
        {
#ifdef OK_NET_POINT
            OK_NET_POINT(scans, 1);
#endif
            if (slot.used && slot.core->local() == local && slot.core->peer() == peer)
            {
                return &slot;
            }
        }
        return nullptr;
    }

    BufferOwner& owner_for(u32 uid)
    requires dynamic
    {
        BufferOwner* free{};
        for (auto& owner : owners_)
        {
            if (!owner.bytes.used())
            {
                free = &owner;
            }
            else if (owner.uid == uid)
            {
                return owner;
            }
        }
        // One extra entry covers a replacement before orphan eviction.
        free->uid = uid;
        free->idle_growth = false;
        return *free;
    }

    enum class Resize
    {
        automatic,
        pin,
        trim
    };

    static BufferPool::Charge charge(const ConnectionSlot& slot, bool send)
    requires dynamic
    {
        const usize size = send ? slot.core->tx_.size() : slot.core->rx_.size();
        const usize initial = send ? SendBytes : ReceiveBytes;
        if (send ? slot.sizes.send : slot.sizes.receive)
        {
            return {size};
        }
        const usize base = Core::min(size, initial);
        return {base, size - base};
    }

    Status resize(ConnectionSlot& slot, bool send, usize size, Resize mode = Resize::automatic)
    requires dynamic
    {
        auto& core = *slot.core;
        auto& ring = send ? core.tx_ : core.rx_;
        if (!slot.owner || ring.empty())
        {
            return Status::not_initialized("TCP buffers released");
        }
        const auto previous = charge(slot, send);
        if (mode == Resize::pin && size < (send ? core.tx_size_ : core.receive_extent()))
        {
            return Status::busy("TCP ring still holds data or advertised credit");
        }
        if (size == ring.size() && (mode != Resize::pin || !previous.growth))
        {
            return {};
        }
        const usize base = mode == Resize::pin ? size : Core::min(size, send ? SendBytes : ReceiveBytes);
        const BufferPool::Charge next{base, size - base};
        auto fresh = buffers_.acquire(storage_, *slot.owner, size, next, previous);
        if (!fresh)
        {
            return fresh.status();
        }
        auto old = core.replace_ring(send, fresh.value());
        if (!buffers_.release(storage_, *slot.owner, old, previous, next))
        {
            retired_ = true;
            return Status::io_error("TCP ring release failed");
        }
        return {};
    }

    bool restore_receive(ConnectionSlot& slot, usize needed)
    requires dynamic
    {
        const auto& core = *slot.core;
        const usize target = buffer_size(core.rx_size_ + core.honored_);
        const usize minimum = buffer_size(needed);
        auto status =
            with_reclaim(slot.uid, target - core.rx_.size(), [&] { return resize(slot, false, target); }, &slot);
        if (status.code() != StatusCode::no_memory || retired_)
        {
            return status.ok();
        }
        // Probe page counts without copying the ring or holding two replacements.
        const auto room = core.rx_.size() + buffers_.growth_room(*slot.owner);
        usize high = Core::min(target - buffer_page, room) / buffer_page;
        usize low = minimum / buffer_page;
        if (high < low)
        {
            return false;
        }
        const auto previous = charge(slot, false);
        while (low < high)
        {
            const auto mid = (low + high + 1) / 2;
            const auto size = mid * buffer_page;
            const BufferPool::Charge next{previous.base, size - previous.base};
            auto trial = buffers_.acquire(storage_, *slot.owner, size, next, previous);
            if (!trial)
            {
                if (trial.status().code() != StatusCode::no_memory)
                {
                    return false;
                }
                high = mid - 1;
                continue;
            }
            if (!buffers_.release(storage_, *slot.owner, trial.value(), next, previous))
            {
                retired_ = true;
                return false;
            }
            low = mid;
        }
        // A concurrent allocator may have taken the largest run since the probe.
        status = resize(slot, false, low * buffer_page);
        return status
               || (status.code() == StatusCode::no_memory && low * buffer_page > minimum
                   && resize(slot, false, minimum));
    }

    bool trim(ConnectionSlot& slot, u64 now, bool pressure = false)
    requires dynamic
    {
        const auto& core = *slot.core;
        bool changed = false;
        if (!core.tx_size_ && core.tx_.size() > SendBytes && (!slot.sizes.send || slot.closing)
            && (pressure || slot.closing || (slot.trim_send && now >= slot.trim_send)))
        {
            slot.trim_send = 0;
            changed = resize(slot, true, SendBytes, Resize::trim).ok();
        }
        if (!core.rx_size_ && !core.ooo_count_ && core.rx_.size() > ReceiveBytes
            && (!slot.sizes.receive || slot.closing)
            && (pressure || slot.closing || (slot.trim_receive && now >= slot.trim_receive)))
        {
            slot.trim_receive = 0;
            if (resize(slot, false, ReceiveBytes, Resize::trim))
            {
                slot.drained = 0;
                changed = true;
            }
        }
        if (changed)
        {
            bump(slot);
        }
        idle_rings(slot, now);
        return changed;
    }

    void idle_rings(ConnectionSlot& slot, u64 now)
    requires dynamic
    {
        const auto& core = *slot.core;
        const auto update = [now, &slot](u64& at, bool empty)
        {
            if (!empty)
            {
                at = 0;
            }
            else if (!at)
            {
                at = deadline(now, buffer_idle_ms);
                slot.owner->idle_growth = true;
            }
        };
        update(slot.trim_send, !core.tx_size_ && !slot.sizes.send && core.tx_.size() > SendBytes);
        update(
            slot.trim_receive,
            !core.rx_size_ && !core.ooo_count_ && !slot.sizes.receive && core.rx_.size() > ReceiveBytes
        );
    }

    // Both allocations precede publication. Retried final ACKs see the original SYN-ACK.
    Status promote(ConnectionSlot& slot)
    requires dynamic
    {
        auto& core = *slot.core;
        const usize tx = slot.sizes.send ? buffer_size(slot.sizes.send) : SendBytes;
        const usize rx = slot.sizes.receive ? buffer_size(slot.sizes.receive) : ReceiveBytes;
        const auto old_tx = charge(slot, true), old_rx = charge(slot, false);
        const auto first =
            tx == core.tx_.size() ? Result<Ring>{core.tx_} : buffers_.acquire(storage_, *slot.owner, tx, {tx}, old_tx);
        if (!first)
        {
            return first.status();
        }
        const auto second =
            rx == core.rx_.size() ? Result<Ring>{core.rx_} : buffers_.acquire(storage_, *slot.owner, rx, {rx}, old_rx);
        if (!second)
        {
            if (tx != core.tx_.size() && !buffers_.release(storage_, *slot.owner, first.value(), {tx}, old_tx))
            {
                retired_ = true;
            }
            return second.status();
        }
        const bool sent = tx == core.tx_.size() || buffers_.release(storage_, *slot.owner, core.tx_, old_tx, {tx});
        const bool received = rx == core.rx_.size() || buffers_.release(storage_, *slot.owner, core.rx_, old_rx, {rx});
        if (!sent || !received)
        {
            retired_ = true;
        }
        core.tx_ = first.value();
        core.rx_ = second.value();
        return status();
    }

    void grow(ConnectionSlot& slot, bool send)
    requires dynamic
    {
        auto& core = *slot.core;
        auto& retry = send ? slot.retry_send : slot.retry_receive;
        const auto size = send ? core.tx_.size() : core.rx_.size();
        const usize limit = core.scaled_ ? buffer_limit : 65536;
        if (now_ >= retry && size < limit && !resize(slot, send, Core::min(size * 2, limit)))
        {
            // Do not retry a failed contiguous allocation on every packet.
            retry = deadline(now_, 1000);
        }
    }

    void acknowledged_bytes(ConnectionSlot& slot, usize buffered)
    {
        if constexpr (dynamic)
        {
            const auto& core = *slot.core;
            if (!slot.sizes.send && buffered > core.tx_size_ && core.sending() && buffered >= core.tx_.size() / 2
                && core.cc_.window() >= core.tx_.size() / 2 && !core.write_shutdown_)
            {
                grow(slot, true);
            }
        }
    }

    void received_bytes(ConnectionSlot& slot, usize count)
    {
        if constexpr (dynamic)
        {
            const auto& core = *slot.core;
            if (!core.rx_size_ && (core.state_ == State::time_wait || core.state_ == State::closed))
            {
                release_rings(slot);
                return;
            }
            if (slot.sizes.receive || core.eof_ || core.state_ == State::closed)
            {
                idle_rings(slot, now_);
                return;
            }
            // A reader draining half a window within one RTT can use more space.
            if (now_ > slot.interval)
            {
                slot.drained = 0;
                slot.interval = deadline(now_, core.srtt8_ ? (core.srtt8_ + 7) / 8 : 100);
            }
            slot.drained += count;
            if (slot.drained >= core.rx_.size() / 2)
            {
                slot.drained = 0;
                grow(slot, false);
            }
            idle_rings(slot, now_);
        }
    }

    static usize initial_size(u32 requested, usize initial, bool passive)
    {
        return passive ? Core::min(buffer_page, initial) : requested ? buffer_size(requested) : initial;
    }

    static usize pair_bytes(BufferSizes sizes, bool passive)
    {
        return initial_size(sizes.send, SendBytes, passive) + initial_size(sizes.receive, ReceiveBytes, passive);
    }

    static bool evictable(const ConnectionSlot& slot)
    {
        return slot.used && slot.closing && !slot.accept_operation && slot.core->state_ == State::fin_wait_2;
    }

    template <class Attempt>
    Status with_reclaim(u32 uid, usize bytes, Attempt attempt, ConnectionSlot* restoring = nullptr)
    requires dynamic
    {
        auto result = attempt();
        if (result.code() != StatusCode::no_memory || retired_)
        {
            return result;
        }
        bool local_growth = false;
        if (restoring)
        {
            auto& owner = *restoring->owner;
            local_growth = bytes > buffers_.growth_room(owner.bytes, owner.growth);
            // Always try the allocation. Repeat the sweep only after a pause or a newly idle sibling.
            if (now_ < restoring->retry_receive && !owner.idle_growth)
            {
                return result;
            }
            restoring->retry_receive = deadline(now_, 1000);
        }
        bool shrunk = false;
        for (usize i = 0; i < Connections; ++i)
        {
#ifdef OK_NET_POINT
            OK_NET_POINT(scans, 1);
#endif
            auto& slot = connections_[i];
            if (&slot != restoring && slot.used && (!local_growth || slot.uid == uid)
                && (slot.trim_send || slot.trim_receive) && !selected(i))
            {
                shrunk |= trim(slot, now_, true);
                schedule(i);
            }
        }
        if (restoring)
        {
            // A failed trim rearmed its own deadline during the sweep.
            restoring->owner->idle_growth = false;
        }
        if (shrunk)
        {
            result = attempt();
        }
        while (result.code() == StatusCode::no_memory && !retired_)
        {
            if (restoring && bytes > buffers_.growth_room(*restoring->owner))
            {
                break; // Evicting an orphan cannot lift the automatic growth limit.
            }
            const auto& account = owner_for(uid).bytes;
            const bool local = bytes > account.limit() - account.used();
            ConnectionSlot* oldest{};
            usize recoverable{};
            for (usize i = 0; i < Connections; ++i)
            {
                auto& slot = connections_[i];
                if (!selected(i) && evictable(slot) && (!local || slot.uid == uid))
                {
                    recoverable += charge(slot, true).base + charge(slot, false).base;
                    if (!oldest || slot.retire_deadline < oldest->retire_deadline)
                    {
                        oldest = &slot;
                    }
                }
            }
            // Do not sacrifice unrelated orphans to an unsatisfiable quota.
            if (!oldest || (local && bytes > account.limit() - account.used() + recoverable)
                || (!local && bytes > recoverable && buffers_.full(bytes - recoverable)))
            {
                break;
            }
            reclaim(*oldest);
            result = attempt();
        }
        return result;
    }

    Status acquire_with_reclaim(usize index, u32 uid, BufferSizes sizes, bool passive)
    {
        if constexpr (dynamic)
        {
            return with_reclaim(
                uid,
                pair_bytes(sizes, passive),
                [&] { return acquire_core(index, uid, sizes, passive); }
            );
        }
        return acquire_core(index, uid, sizes, passive);
    }

    Status acquire_core(usize index, u32 uid, BufferSizes sizes, bool passive)
    {
        if (index >= Connections)
        {
            return Status::invalid_argument("invalid TCP slot");
        }
        auto& slot = connections_[index];
        if (index < Inline)
        {
            slot.core = &inline_cores_[index];
        }
        else if (!slot.used)
        {
            static_assert(
                !dynamic || sizeof(Core) <= 1024,
                "a connection record takes more than a third of a slab page"
            );
            auto block = storage_.allocate(sizeof(Core), charge_);
            if (!block)
            {
                return block.status();
            }
            slot.core = ::new (block.value()) Core{};
        }
        if constexpr (dynamic)
        {
            auto& owner = owner_for(uid);
            const usize tx = initial_size(sizes.send, SendBytes, passive);
            const usize rx = initial_size(sizes.receive, ReceiveBytes, passive);
            auto& core = *slot.core;
            if (slot.used && core.tx_.size() == tx && core.rx_.size() == rx && !charge(slot, true).growth
                && !charge(slot, false).growth)
            {
                // Reuse an orphan without another allocation, including across UIDs.
                if (slot.owner != &owner)
                {
                    if (auto s = owner.bytes.charge(tx + rx); !s)
                    {
                        return s;
                    }
                    slot.owner->bytes.uncharge(tx + rx);
                }
            }
            else
            {
                auto first = buffers_.acquire(storage_, owner, tx, {tx});
                auto second = first ? buffers_.acquire(storage_, owner, rx, {rx}) : Result<Ring>{first.status()};
                if (!second)
                {
                    if (first && !buffers_.release(storage_, owner, first.value(), {tx}))
                    {
                        retired_ = true;
                    }
                    if (!slot.used)
                    {
                        release_core(slot);
                    }
                    return second.status();
                }
                release_rings(slot);
                core.tx_ = first.value();
                core.rx_ = second.value();
            }
            // A small fixed receive ring can advertise every byte exactly.
            core.offer_shift_ = sizes.receive && buffer_size(sizes.receive) <= 65535 ? 0 : Core::local_shift;
            slot.owner = &owner;
            slot.sizes = sizes;
            slot.drained = slot.interval = slot.retry_send = slot.retry_receive = slot.trim_send = slot.trim_receive =
                0;
        }
        if (slot.used)
        {
            reclaim(slot, true);
        }
        slot.uid = uid;
        return {};
    }

    void release_rings(ConnectionSlot& slot)
    requires dynamic
    {
        if (slot.owner)
        {
            auto& core = *slot.core;
            const bool tx = core.tx_.empty() || buffers_.release(storage_, *slot.owner, core.tx_, charge(slot, true));
            const bool rx = buffers_.release(storage_, *slot.owner, core.rx_, charge(slot, false));
            core.tx_ = core.rx_ = {};
            slot.trim_send = slot.trim_receive = 0;
            if (!tx || !rx)
            {
                retired_ = true;
            }
            slot.owner = nullptr;
        }
    }

    void release_core(ConnectionSlot& slot)
    {
        if constexpr (dynamic)
        {
            release_rings(slot);
        }
        if (static_cast<usize>(&slot - connections_.data()) >= Inline)
        {
            slot.core->~Core();
            if (!storage_.release(slot.core, sizeof(Core), charge_))
            {
                slot.exhausted = true;
                retired_ = true;
            }
        }
        slot.core = nullptr;
    }

    Result<usize> vacant(u32 uid)
    {
        usize owned{};
        for (const auto& slot : connections_)
        {
            owned += slot.used && slot.uid == uid;
        }
        const bool quota = owned >= user_connections;
        usize oldest = Connections;
        for (usize i = 0; i < Connections; ++i)
        {
            auto& slot = connections_[i];
            if (slot.exhausted || slot.generation == limits_.generation_max)
            {
                continue;
            }
            if (!slot.used && !quota)
            {
                return i;
            }
            if (evictable(slot) && !selected(i) && (!quota || slot.uid == uid)
                && (oldest == Connections || slot.retire_deadline < connections_[oldest].retire_deadline))
            {
                oldest = i;
            }
        }
        if (oldest != Connections)
        {
            return oldest;
        }
        return Status::no_memory(quota ? "TCP connection quota reached" : "TCP connection pool is exhausted");
    }

    void allocate(ConnectionSlot& slot)
    {
        ++slot.generation;
        if (slot.core->local().address.loopback())
        {
            ++local_count_;
        }
        slot.sequence = 1;
        slot.references = 1;
        slot.used = true;
        ++connection_count_;
        slot.reuse_port = slot.terminal = slot.parent = slot.closing = slot.abort_pending = false;
        slot.parent_generation = slot.queue_order = slot.retire_deadline = slot.accept_operation =
            slot.accept_queue_order = 0;
        slot.parent_slot = 0;
        slot.reverse = 0;
        schedule(static_cast<usize>(&slot - connections_.data()));
    }

    bool selected(usize i) const
    {
        return pending_ && ticket_.slot == i;
    }

    usize children(usize owner) const
    {
        usize count{};
        for (const auto& slot : connections_)
        {
            if (slot.used && slot.parent && slot.parent_slot == owner
                && slot.parent_generation == listeners_[owner].generation)
            {
                ++count;
            }
        }
        return count;
    }

    // Direct segments consume serial space but expose no packet ticket.
    // Fold their bounded counts before the next exclusive transmission.
    void fold_local_transmits()
    {
        if (!local_pending_)
        {
            return;
        }
        for (auto& count : local_transmits_)
        {
            transmit_serial_ += std::exchange(count, 0);
        }
        local_pending_ = false;
    }

    bool direct_capacity(const ConnectionSlot& slot, bool send, usize count) const
    {
        if constexpr (dynamic)
        {
            const auto& core = *slot.core;
            // Ring growth and its provider failure path require exclusive service.
            if (send)
            {
                return core.tx_size_ + count < core.tx_.size() / 2;
            }
            const auto copied = count < core.rx_size_ ? count : core.rx_size_;
            return slot.drained + copied < core.rx_.size() / 2;
        }
        return true;
    }

    void mark_changed(usize index)
    {
        changed_ = true;
        changes_[index / 32] |= u32{1} << (index % 32);
    }

    void bump(ConnectionSlot& slot)
    {
        mark_changed(static_cast<usize>(&slot - connections_.data()));
        if (slot.terminal)
        {
            return;
        }
        if (slot.sequence == limits_.readiness_max)
        {
            slot.terminal = true;
            slot.abort_pending = true;
        }
        else
        {
            ++slot.sequence;
        }
    }

    void bump(ListenerSlot& slot)
    {
        mark_changed(Connections + static_cast<usize>(&slot - listeners_.data()));
        if (!slot.terminal)
        {
            if (slot.sequence == limits_.readiness_max)
            {
                slot.terminal = true;
            }
            else
            {
                ++slot.sequence;
            }
        }
    }

    bool ensure_connection(usize i)
    {
        auto& slot = connections_[i];
        if (slot.terminal || slot.sequence == limits_.readiness_max)
        {
            slot.terminal = true;
            slot.abort_pending = true;
            mark_changed(i);
            settle(i, now_);
            return false;
        }
        return true;
    }

    bool ensure_listener(usize i)
    {
        auto& slot = listeners_[i];
        if (slot.terminal || slot.sequence == limits_.readiness_max)
        {
            close_listener(i, now_);
            return false;
        }
        return true;
    }

    struct Observation
    {
        usize send_buffered{}, receive_buffered{};
        u32 peer_window{}, receive_window{}, send_unacknowledged{}, receive_next{};
        State state{};
        Failure failure{};
        bool error_pending{}, eof{}, write_shutdown{}, prepared{};
        bool operator==(const Observation&) const = default;
    };

    static Observation observe(const Core& core)
    {
        return {
            core.tx_size_,
            core.rx_size_,
            core.peer_window_,
            core.window(),
            core.snd_una_,
            core.rcv_nxt_,
            core.state_,
            core.failure_,
            core.failure_ != Failure::none && !core.error_reported_,
            core.eof_ || core.read_shutdown_,
            core.write_shutdown_,
            core.plan_.active
        };
    }

    void reclaim(ConnectionSlot& slot, bool reuse = false)
    {
        mark_changed(static_cast<usize>(&slot - connections_.data()));
        // Protocol retirement can consume the queue edge while a copied accept
        // still owns its exact generation. Only cancellation retires that hold.
        if (slot.accept_operation)
        {
            static_cast<void>(slot.core->abort());
            slot.references = 0;
            slot.parent = false;
            slot.queue_order = 0;
            slot.closing = true;
            slot.terminal = true;
            slot.abort_pending = false;
            return;
        }
        static_cast<void>(slot.core->abort());
        if (slot.reverse)
        {
            auto& peer = connections_[slot.reverse - 1];
            if (peer.reverse == static_cast<usize>(&slot - connections_.data()) + 1)
            {
                peer.reverse = 0;
            }
            slot.reverse = 0;
        }
        if (slot.core->local().address.loopback())
        {
            --local_count_;
        }
        if (!reuse)
        {
            release_core(slot);
        }
        slot.used = false;
        schedule(static_cast<usize>(&slot - connections_.data()));
        --connection_count_;
        slot.references = 0;
        slot.parent = false;
        slot.queue_order = 0;
        slot.closing = false;
        slot.abort_pending = false;
    }

    void close_listener(usize owner, u64 now)
    {
        auto& listener_slot = listeners_[owner];
        listener_slot.used = false;
        listener_slot.references = 0;
        for (usize i = 0; i < Connections; ++i)
        {
            auto& child = connections_[i];
            if (!child.used || !child.parent || child.parent_slot != owner
                || child.parent_generation != listener_slot.generation)
            {
                continue;
            }
            // A queued local child has no application to finish the close.
            // Its client must see the reset even if it never sends again.
            if (child.core->local().address.loopback())
            {
                if (auto* client = tuple(child.core->peer(), child.core->local()); client && client != &child)
                {
                    const auto state = client->core->state_;
                    if (client->core->abort(state == State::syn_sent ? Failure::refused : Failure::reset))
                    {
                        bump(*client);
                        settle(static_cast<usize>(client - connections_.data()), now);
                    }
                }
            }
            child.parent = false;
            child.queue_order = 0;
            child.closing = true;
            child.abort_pending = true;
            child.retire_deadline = deadline(now, retirement_ms);
            settle(i, now);
        }
    }

    void settle(usize i, u64 now)
    {
        settle_connection(i, now);
        schedule(i);
    }

    void settle_connection(usize i, u64 now)
    {
        auto& slot = connections_[i];
        if (!slot.used || selected(i))
        {
            return;
        }
        auto state = slot.core->state_;
        if (slot.parent)
        {
            auto& owner = listeners_[slot.parent_slot];
            if (!owner.used || owner.generation != slot.parent_generation || state == State::closed
                || state == State::listen || slot.terminal)
            {
                bump(owner);
                reclaim(slot);
                return;
            }
            if (!slot.queue_order && (state == State::established || state == State::close_wait))
            {
                if (accept_serial_ == ~u64{0})
                {
                    bump(owner);
                    reclaim(slot);
                    return;
                }
                slot.queue_order = ++accept_serial_;
                bump(owner);
            }
        }
        if (slot.abort_pending)
        {
            static_cast<void>(slot.core->abort());
            slot.abort_pending = false;
            state = slot.core->state_;
        }
        if constexpr (dynamic)
        {
            if (state == State::time_wait && slot.owner)
            {
                slot.trim_send = slot.trim_receive = 0;
                if (slot.closing || !slot.core->rx_size_)
                {
                    slot.core->rx_size_ = 0;
                    release_rings(slot);
                }
                else if (!slot.core->tx_.empty())
                {
                    // A live reader still owns the bytes preceding FIN.
                    if (!buffers_.release(storage_, *slot.owner, slot.core->tx_, charge(slot, true)))
                    {
                        retired_ = true;
                    }
                    slot.core->tx_ = {};
                }
            }
            else if (!slot.closing)
            {
                if ((slot.trim_send && now >= slot.trim_send) || (slot.trim_receive && now >= slot.trim_receive))
                {
                    trim(slot, now);
                }
                else
                {
                    idle_rings(slot, now);
                }
            }
        }
        if (!slot.closing)
        {
            return;
        }
        if ((now >= slot.retire_deadline && state != State::time_wait)
            || (state == State::closed && !slot.core->reset_pending()) || state == State::listen
            || state == State::syn_sent || state == State::syn_received)
        {
            reclaim(slot);
            return;
        }
        // Local delivery holds no delayed packets. Keep TIME_WAIT until
        // the other end has taken the last ACK, including crossed FINs.
        if (state == State::time_wait && slot.core->local().address.loopback())
        {
            auto* peer = tuple(slot.core->peer(), slot.core->local());
            if (!peer || peer->core->state_ == State::closed || peer->core->state_ == State::time_wait)
            {
                reclaim(slot);
                return;
            }
        }
        if (state != State::time_wait)
        {
            if (!slot.core->orphan(now))
            {
                reclaim(slot);
            }
            else if constexpr (dynamic)
            {
                trim(slot, now);
            }
        }
    }

    const u64 identity_{};
    const EndpointLimits limits_{};
    std::array<Core, Inline> inline_cores_{};
    Storage storage_{};
    BufferPool buffers_{};
    std::array<BufferOwner, dynamic ? Connections + 1 : 0> owners_{};
    memory::ChargeAccount charge_{Connections * ((sizeof(Core) + 4095) / 4096) * 4096};
    std::array<ConnectionSlot, Connections> connections_{};
    std::array<Work, 2 * leaves> work_{};
    std::array<ListenerSlot, Listeners> listeners_{};
    // Socket calls and the poller share the same coalesced readiness edges.
    std::array<u32, Connections> local_transmits_{};
    bool local_pending_{};
    std::array<u32, (Connections + Listeners + 31) / 32> changes_{};
    std::optional<u64> timed_{};
    u64 now_{}, transmit_serial_{}, accept_serial_{}, accept_operation_serial_{};
    u16 round_robin_{}, local_round_robin_{};
    u16 mtu_{1500}, ipv6_mtu_{1500};
    usize local_count_{}, connection_count_{}, accept_holds_{};
    TransmitTicket ticket_{};
    bool pending_{}, retired_{}, callback_{}, changed_{};
};
} // namespace ok::net::tcp

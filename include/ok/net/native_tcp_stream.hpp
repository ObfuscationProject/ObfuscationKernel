#pragma once
#include <ok/net/tcp_endpoints.hpp>
#include <ok/net/tcp_stream_handle.hpp>

namespace ok::user::native
{
class TcpOriginalDescription;
} // namespace ok::user::native

namespace ok::sched
{
class ProcObserver;
} // namespace ok::sched

namespace ok::net
{
struct TcpStreamCapacity
{
    u64 generation_max{~u64{0}};
    usize owners{192};
    u64 operation_max{~u64{0}};
};

struct TcpAcceptReservation
{
    TcpStreamHandle listener{}, stream{};
    u64 operation{};
    tcp::AcceptPreview endpoint{};
};
// The socket layer's view of a connection attempt (Linux `socket.state`):
// a nonblocking connect stays `connecting` until a later connect observes
// its outcome, as `__inet_stream_connect` does.
enum class TcpSocketState : u8
{
    unconnected,
    connecting,
    connected
};

// Options a socket stores for getsockopt. An accepted stream inherits its
// listener's options, as `sk_clone` copies them.
struct TcpSocketOptions
{
    bool reuse_address{}, keep_alive{}, no_delay{}, reuse_port{};
    u64 send_timeout_us{}, receive_timeout_us{};
    bool cork{}, quick_ack{};
    u32 user_timeout_ms{};
    tcp::KeepAlive keep{};
    bool v6_only{true}, bound_device{}, loop_device{}, oob_inline{};
    friend constexpr bool operator==(const TcpSocketOptions&, const TcpSocketOptions&) = default;
};

// `family` is the socket() domain; an unbound local endpoint is its
// unspecified address. `automatic` marks a local endpoint listen or connect chose
// (inet_autobind); a disconnect drops it again.
struct TcpStreamSnapshot
{
    TcpStreamHandle handle{};
    tcp::Endpoint local{};
    std::optional<tcp::Handle> endpoint{};
    Family family{Family::ipv4};
    TcpSocketState state{TcpSocketState::unconnected};
    bool automatic{};
    TcpSocketOptions options{};
};

// The scheduler emits actual close/exec/exit events. A callback retains no
// caller buffer and must consume its wait edge before releasing its OFD pin.
struct TcpWaitObserver
{
    void* context{};
    void (*closed)(void*, const void*, i32, u16){};
    void (*process_cancelled)(void*, u64){};
    void (*channel_changed)(void*, TcpStreamHandle, std::optional<tcp::Handle>){};
};

class NativeTcpStreamService final
{
    friend class sched::ProcObserver;

public:
    using Table = tcp::EndpointTable<160, 32, 64, 16384, 16384, 1460, 0>;
    static constexpr usize stream_capacity = 192, user_streams = 128;

    explicit NativeTcpStreamService(
        tcp::TableIdentity identity,
        TcpStreamCapacity capacity = {},
        tcp::EndpointLimits limits = {}
    )
        : table_{identity, limits}
        , identity_{identity.value}
        , capacity_{capacity}
    {
    }

    NativeTcpStreamService(const NativeTcpStreamService&) = delete;
    NativeTcpStreamService& operator=(const NativeTcpStreamService&) = delete;
    NativeTcpStreamService(NativeTcpStreamService&&) = delete;
    NativeTcpStreamService& operator=(NativeTcpStreamService&&) = delete;

    [[nodiscard]] Table& endpoints()
    {
        return table_;
    }

    [[nodiscard]] const Table& endpoints() const
    {
        return table_;
    }

    [[nodiscard]] u64 now() const
    {
        return table_.now();
    }

    [[nodiscard]] usize active_streams() const
    {
        usize count{};
        for (const auto& entry : streams_)
        {
            count += entry.used || entry.closing || entry.reservation;
        }
        return count;
    }

    [[nodiscard]] usize prepared_accepts() const
    {
        usize count{};
        for (const auto& entry : streams_)
        {
            count += entry.reservation != 0;
        }
        return count;
    }

    [[nodiscard]] usize pending_closes() const
    {
        return closing_;
    }

    [[nodiscard]] bool valid(TcpStreamHandle handle) const
    {
        return find(handle) != nullptr;
    }

    [[nodiscard]] Result<std::optional<tcp::Handle>> transfer_endpoint(TcpStreamHandle handle) const
    {
        if (const auto* entry = find(handle))
        {
            return entry->endpoint;
        }
        return stale();
    }

    [[nodiscard]] Result<TcpStreamSnapshot> snapshot(TcpStreamHandle handle) const
    {
        const auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        return TcpStreamSnapshot{
            handle,
            entry->local,
            entry->endpoint,
            entry->family,
            entry->state,
            entry->automatic,
            entry->options
        };
    }

    Status set_wait_observer(TcpWaitObserver observer)
    {
        if (observer_.context && observer_.context != observer.context)
        {
            return Status::busy("TCP wait observer is already bound");
        }
        if (!observer.context || !observer.closed || !observer.process_cancelled)
        {
            return Status::invalid_argument("TCP wait observer is incomplete");
        }
        observer_ = observer;
        return {};
    }

    Status clear_wait_observer(void* context)
    {
        if (observer_.context != context)
        {
            return Status::invalid_argument("foreign TCP wait observer");
        }
        observer_ = {};
        return {};
    }

    void descriptor_closed(const void* resources, i32 fd, u16 description)
    {
        if (original_context_)
        {
            original_closed_(original_context_, resources, fd, description);
        }
        if (observer_.context)
        {
            observer_.closed(observer_.context, resources, fd, description);
        }
    }

    void cancel_process(u64 pid)
    {
        if (observer_.context)
        {
            observer_.process_cancelled(observer_.context, pid);
        }
    }

    Result<TcpStreamHandle> open(Family family = Family::ipv4, u32 uid = 0)
    {
        if (auto status = table_.status(); !status)
        {
            return status;
        }
        auto selected = vacant(uid);
        if (!selected)
        {
            return selected.status();
        }
        streams_[selected.value()].uid = uid;
        return allocate(selected.value(), {family == Family::ipv6 ? IpAddress{wire::Ipv6{}} : IpAddress{}, 0}, {});
    }

    Status close(TcpStreamHandle handle)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        // Revoke the external edge once. ISS callback reentry can defer the
        // endpoint release into this private record, which cannot be reused.
        entry->used = false;
        entry->closing = true;
        ++closing_;
        return drain(*entry);
    }

    Status drain_closes()
    {
        if (!closing_)
        {
            return {};
        }
        Status first{};
        for (auto& entry : streams_)
        {
            if (entry.closing)
            {
                auto status = drain(entry);
                if (!status && first)
                {
                    first = status;
                }
            }
        }
        return first;
    }

    Status bind(TcpStreamHandle handle, tcp::Endpoint local, bool automatic = false, bool wildcard = false)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (entry->endpoint || entry->local.port)
        {
            return Status::invalid_argument("TCP stream is already bound or started");
        }
        if (entry->family == Family::ipv6 && !entry->options.v6_only)
        {
            local.address = local.address.unmapped();
        }
        if (local.address.family != entry->family && (entry->options.v6_only || entry->family != Family::ipv6))
        {
            return Status::invalid_argument("TCP endpoint family differs from the stream");
        }
        if (!local.port || (!local.address.unicast() && !(wildcard && local.address.unspecified())))
        {
            return Status::invalid_argument("TCP bind requires a specified unicast endpoint");
        }
        auto reserved =
            table_
                .reserved_for_bind(local, entry->uid, entry->options.reuse_port && !automatic, !entry->options.v6_only);
        if (!reserved)
        {
            return reserved.status();
        }
        if (reserved.value())
        {
            return Status::already_exists("TCP local endpoint is reserved by protocol ownership");
        }
        for (const auto& other : streams_)
        {
            if ((other.used || other.closing)
                && other.local.overlaps(local, !other.options.v6_only, !entry->options.v6_only)
                // Explicit SO_REUSEADDR binds can coexist before listen.
                // Protocol reservations and listener uniqueness still apply.
                && !(
                    entry->options.reuse_address && other.options.reuse_address && !automatic && !other.automatic
                    && other.used && !other.closing && !other.endpoint
                )
                && !(
                    entry->options.reuse_port && !automatic && other.options.reuse_port && !other.automatic
                    && other.uid == entry->uid
                ))
            {
                return Status::already_exists("TCP local endpoint is reserved by a stream owner");
            }
        }
        entry->local = local;
        entry->automatic = automatic;
        return {};
    }

    Status listen(TcpStreamHandle handle, usize backlog)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (entry->endpoint)
        {
            return Status::invalid_argument("TCP stream has already started");
        }
        auto endpoint = table_.listen(
            entry->local,
            backlog,
            entry->uid,
            entry->options.reuse_port,
            entry->buffers,
            !entry->options.v6_only,
            entry->options.bound_device ? (entry->options.loop_device ? 2 : 1) : 0
        );
        if (!endpoint)
        {
            return endpoint.status();
        }
        entry->endpoint = endpoint.value();
        if (observer_.channel_changed)
        {
            observer_.channel_changed(observer_.context, handle, entry->endpoint);
        }
        return {};
    }

    Status connect(TcpStreamHandle handle, tcp::Endpoint peer, u32 iss, u64 now, IpAddress source = {})
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (entry->endpoint)
        {
            return Status::already_exists("TCP stream has already started");
        }
        if (entry->family == Family::ipv6 && !entry->options.v6_only)
        {
            peer.address = peer.address.unmapped();
        }
        if (peer.address.family != entry->family && (entry->options.v6_only || entry->family != Family::ipv6))
        {
            return Status::invalid_argument("TCP endpoint family differs from the stream");
        }
        if (entry->options.bound_device && entry->options.loop_device != peer.address.loopback())
        {
            return Status::not_found("TCP route outside bound device");
        }
        auto local = entry->local;
        if (local.address.unspecified() && source.family == peer.address.family)
        {
            local.address = source;
        }
        auto endpoint = table_.connect(
            local,
            peer,
            iss,
            now,
            entry->uid,
            entry->buffers,
            entry->options.reuse_port && !entry->automatic
        );
        if (!endpoint)
        {
            return endpoint.status();
        }
        entry->endpoint = endpoint.value();
        apply_output(*entry);
        entry->state = TcpSocketState::connecting;
        if (observer_.channel_changed)
        {
            observer_.channel_changed(observer_.context, handle, entry->endpoint);
        }
        return {};
    }

    // A connect that observed its attempt established.
    Status mark_connected(TcpStreamHandle handle)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (entry->state != TcpSocketState::connecting)
        {
            return Status::invalid_argument("TCP stream is not connecting");
        }
        entry->state = TcpSocketState::connected;
        return {};
    }

    // A connect that observed its attempt closed (`sk->prot->disconnect`):
    // the connection is released and the stream is unconnected again. An
    // explicit binding stays; a local endpoint connect chose is dropped.
    Status disconnect(TcpStreamHandle handle)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (!entry->endpoint || entry->endpoint->kind != tcp::HandleKind::connection)
        {
            return Status::invalid_argument("TCP stream has no connection to drop");
        }
        if (auto status = table_.release(*entry->endpoint, now()); !status)
        {
            return status;
        }
        entry->endpoint.reset();
        entry->state = TcpSocketState::unconnected;
        release_autobind(handle);
        if (observer_.channel_changed)
        {
            observer_.channel_changed(observer_.context, handle, entry->endpoint);
        }
        return {};
    }

    void release_autobind(TcpStreamHandle handle)
    {
        auto* entry = find(handle);
        if (entry && entry->automatic && !entry->endpoint)
        {
            entry->local = {entry->family == Family::ipv6 ? IpAddress{wire::Ipv6{}} : IpAddress{}, 0};
            entry->automatic = false;
        }
    }

    Result<u32> buffer_size(TcpStreamHandle handle, bool send) const
    {
        const auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if (entry->endpoint && entry->endpoint->kind == tcp::HandleKind::connection)
        {
            const auto state = table_.state(*entry->endpoint);
            if (!state)
            {
                return state.status();
            }
            const auto& t = state.value().transport;
            return static_cast<u32>(send ? t.send_capacity : t.receive_capacity);
        }
        const auto configured = send ? entry->buffers.send : entry->buffers.receive;
        return configured ? configured : static_cast<u32>(send ? Table::send_bytes : Table::receive_bytes);
    }

    Status set_buffer(TcpStreamHandle handle, bool send, u32 bytes)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        const auto size = tcp::buffer_size(bytes);
        if (entry->endpoint)
        {
            if (auto status = table_.set_buffer(*entry->endpoint, send, size); !status)
            {
                return status;
            }
        }
        (send ? entry->buffers.send : entry->buffers.receive) = size;
        return {};
    }

    Status set_options(TcpStreamHandle handle, TcpSocketOptions options)
    {
        auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        if ((entry->local.port || entry->endpoint)
            && (entry->options.reuse_port != options.reuse_port || entry->options.v6_only != options.v6_only))
        {
            return Status::invalid_argument("TCP reuse group is fixed at bind");
        }
        const bool flush = options.no_delay && !entry->options.no_delay;
        if (entry->endpoint
            && (options.bound_device != entry->options.bound_device
                || options.loop_device != entry->options.loop_device))
        {
            return Status::invalid_argument("device binding fixed after TCP start");
        }
        entry->options = options;
        apply_output(*entry, flush);
        return {};
    }

    Result<TcpStreamHandle> accept(TcpStreamHandle listener)
    {
        auto endpoint = endpoint_handle(listener);
        if (!endpoint)
        {
            return endpoint.status();
        }
        auto selected = vacant(find(listener)->uid);
        if (!selected)
        {
            return selected.status();
        }
        auto accepted = table_.accept(endpoint.value());
        if (!accepted)
        {
            return accepted.status();
        }
        auto state = table_.state(accepted.value());
        if (!state)
        {
            static_cast<void>(table_.release(accepted.value(), now()));
            return state.status();
        }
        const auto options = find(listener)->options;
        streams_[selected.value()].uid = find(listener)->uid;
        const auto stream = allocate(selected.value(), state.value().local, accepted.value());
        streams_[stream.slot].family = find(listener)->family;
        streams_[stream.slot].state = TcpSocketState::connected;
        streams_[stream.slot].options = options;
        apply_output(streams_[stream.slot]);
        return stream;
    }

    Result<TcpAcceptReservation> prepare_accept(TcpStreamHandle listener)
    {
        auto endpoint = endpoint_handle(listener);
        if (!endpoint)
        {
            return endpoint.status();
        }
        if (endpoint.value().kind != tcp::HandleKind::listener)
        {
            return Status::invalid_argument("TCP accept requires a listener stream");
        }
        if (!capacity_.operation_max || accept_operation_serial_ == capacity_.operation_max)
        {
            return Status::overflow("TCP stream accept operation serial is exhausted");
        }
        auto selected = vacant(find(listener)->uid);
        if (!selected)
        {
            return selected.status();
        }
        auto& entry = streams_[selected.value()];
        const auto operation = ++accept_operation_serial_;
        ++entry.generation;
        entry.uid = find(listener)->uid;
        entry.reservation = operation;
        auto prepared = table_.prepare_accept(endpoint.value());
        if (!prepared)
        {
            entry.reservation = 0;
            return prepared.status();
        }
        entry.prepared = prepared.value();
        entry.prepared_listener = listener;
        return TcpAcceptReservation{
            listener,
            {identity_, entry.generation, static_cast<u32>(selected.value())},
            operation,
            prepared.value()
        };
    }

    [[nodiscard]] Status validate_accept(const TcpAcceptReservation& reservation) const
    {
        const auto* entry = reserved(reservation);
        if (!entry)
        {
            return Status::busy("TCP stream accept reservation is stale");
        }
        const auto* listener = find(reservation.listener);
        if (!listener || !listener->endpoint || *listener->endpoint != reservation.endpoint.ticket.listener)
        {
            return Status::busy("TCP original listener stream was revoked");
        }
        return table_.validate_accept(reservation.endpoint.ticket);
    }

    Result<TcpStreamHandle> commit_accept(const TcpAcceptReservation& reservation)
    {
        if (auto status = validate_accept(reservation); !status)
        {
            return status;
        }
        auto accepted = table_.commit_accept(reservation.endpoint.ticket);
        if (!accepted)
        {
            return accepted.status();
        }
        auto& entry = streams_[reservation.stream.slot];
        // All reservations were checked before endpoint ownership transfer.
        entry.local = reservation.endpoint.local;
        entry.family = find(reservation.listener)->family;
        entry.endpoint = accepted.value();
        entry.prepared = {};
        entry.prepared_listener = {};
        entry.reservation = 0;
        entry.used = true;
        entry.state = TcpSocketState::connected;
        entry.automatic = false;
        entry.options = find(reservation.listener)->options;
        apply_output(entry);
        return reservation.stream;
    }

    Status cancel_accept(const TcpAcceptReservation& reservation)
    {
        auto* entry = reserved(reservation);
        if (!entry)
        {
            return Status::invalid_argument("foreign or stale TCP stream accept cancellation");
        }
        const auto status = table_.cancel_accept(reservation.endpoint.ticket);
        if (!status)
        {
            return status; // Explicit reserved owner prevents reuse until retry.
        }
        entry->prepared = {};
        entry->prepared_listener = {};
        entry->reservation = 0;
        return {};
    }

    [[nodiscard]] Result<tcp::Readiness> readiness(TcpStreamHandle handle) const
    {
        auto endpoint = endpoint_handle(handle);
        return endpoint ? table_.readiness(endpoint.value()) : Result<tcp::Readiness>{endpoint.status()};
    }

    // The stream's pending error, reported once; a stream without an
    // endpoint has none.
    Result<tcp::Failure> take_error(TcpStreamHandle handle, bool soft = false)
    {
        if (!valid(handle))
        {
            return Status::bad_descriptor("stale TCP stream handle");
        }
        auto endpoint = endpoint_handle(handle);
        if (!endpoint)
        {
            return tcp::Failure::none;
        }
        return table_.take_error(endpoint.value(), soft);
    }

    [[nodiscard]] Result<usize> peek(TcpStreamHandle handle, std::span<std::byte> bytes, usize offset = 0) const
    {
        if (aliases({bytes.data(), bytes.size()}))
        {
            return Status::invalid_argument("TCP stream peek aliases its owner");
        }
        auto endpoint = endpoint_handle(handle);
        return endpoint ? table_.peek(endpoint.value(), bytes, offset) : Result<usize>{endpoint.status()};
    }

    Result<usize> read(TcpStreamHandle handle, std::span<std::byte> bytes)
    {
        if (aliases({bytes.data(), bytes.size()}))
        {
            return Status::invalid_argument("TCP stream read aliases its owner");
        }
        auto endpoint = endpoint_handle(handle);
        return endpoint ? table_.read(endpoint.value(), bytes) : Result<usize>{endpoint.status()};
    }

    Result<usize> write(TcpStreamHandle handle, wire::Bytes bytes)
    {
        if (aliases(bytes))
        {
            return Status::invalid_argument("TCP stream write aliases its owner");
        }
        auto endpoint = endpoint_handle(handle);
        return endpoint ? table_.write(endpoint.value(), bytes) : Result<usize>{endpoint.status()};
    }

    Status shutdown_write(TcpStreamHandle handle)
    {
        auto endpoint = endpoint_handle(handle);
        return endpoint ? table_.shutdown_write(endpoint.value()) : endpoint.status();
    }

private:
    friend class ::ok::user::native::TcpOriginalDescription;

    Status bind_original_operation(void* context, void (*closed)(void*, const void*, i32, u16))
    {
        if (original_context_)
        {
            return Status::busy("TCP original immediate operation is already bound");
        }
        if (!context || !closed)
        {
            return Status::invalid_argument("TCP original immediate observer is incomplete");
        }
        original_context_ = context;
        original_closed_ = closed;
        return {};
    }

    Status clear_original_operation(void* context)
    {
        if (original_context_ != context)
        {
            return Status::denied("TCP original immediate observer has a foreign owner");
        }
        original_context_ = nullptr;
        original_closed_ = nullptr;
        return {};
    }

    bool aliases(wire::Bytes bytes) const
    {
        if (bytes.empty())
        {
            return false;
        }
        const auto start = reinterpret_cast<uptr>(bytes.data()), owner = reinterpret_cast<uptr>(this);
        return start >= owner ? start - owner < sizeof(*this) : owner - start < bytes.size();
    }

    struct Stream
    {
        bool used{}, closing{};
        u32 uid{};
        u64 generation{}, reservation{};
        tcp::Endpoint local{};
        std::optional<tcp::Handle> endpoint{};
        Family family{Family::ipv4};
        TcpSocketState state{TcpSocketState::unconnected};
        bool automatic{};
        TcpSocketOptions options{};
        tcp::BufferSizes buffers{};
        tcp::AcceptPreview prepared{};
        TcpStreamHandle prepared_listener{};
    };

    Stream* reserved(const TcpAcceptReservation& reservation)
    {
        const auto handle = reservation.stream;
        if (!reservation.operation || handle.owner != identity_ || !handle.generation || handle.slot >= streams_.size())
        {
            return nullptr;
        }
        auto& entry = streams_[handle.slot];
        return !entry.used && !entry.closing && entry.generation == handle.generation
                       && entry.reservation == reservation.operation && entry.prepared_listener == reservation.listener
                       && entry.prepared.ticket == reservation.endpoint.ticket
                       && entry.prepared.local == reservation.endpoint.local
                       && entry.prepared.peer == reservation.endpoint.peer
                   ? &entry
                   : nullptr;
    }

    const Stream* reserved(const TcpAcceptReservation& reservation) const
    {
        return const_cast<NativeTcpStreamService*>(this)->reserved(reservation);
    }

    Status drain(Stream& entry)
    {
        if (entry.endpoint && !(table_.pools().retired && entry.endpoint->kind == tcp::HandleKind::listener))
        {
            auto status = table_.release(*entry.endpoint, now());
            if (!status)
            {
                return status.code() == StatusCode::busy ? Status::success() : status;
            }
        }
        --closing_;
        const auto generation = entry.generation;
        entry = {};
        entry.generation = generation;
        return {};
    }

    static Status stale()
    {
        return Status::bad_descriptor("TCP stream owner is stale");
    }

    Stream* find(TcpStreamHandle handle)
    {
        return handle.owner == identity_ && handle.generation && handle.slot < streams_.size()
                       && streams_[handle.slot].used && streams_[handle.slot].generation == handle.generation
                   ? &streams_[handle.slot]
                   : nullptr;
    }

    const Stream* find(TcpStreamHandle handle) const
    {
        return const_cast<NativeTcpStreamService*>(this)->find(handle);
    }

    Result<tcp::Handle> endpoint_handle(TcpStreamHandle handle) const
    {
        const auto* entry = find(handle);
        if (!entry)
        {
            return stale();
        }
        return entry->endpoint
                   ? Result<tcp::Handle>{*entry->endpoint}
                   : Result<tcp::Handle>{Status::invalid_argument("TCP stream is not connected or listening")};
    }

    Result<usize> vacant(u32 uid) const
    {
        if (!identity_ || !capacity_.generation_max || !capacity_.owners || capacity_.owners > streams_.size())
        {
            return Status::invalid_argument("invalid TCP stream owner capacity");
        }
        usize owned{};
        for (const auto& entry : streams_)
        {
            owned += (entry.used || entry.reservation || entry.closing) && entry.uid == uid;
        }
        if (owned >= user_streams)
        {
            return Status::no_memory("TCP stream quota reached");
        }
        for (usize i = 0; i < capacity_.owners; ++i)
        {
            if (!streams_[i].used && !streams_[i].closing && !streams_[i].reservation
                && streams_[i].generation < capacity_.generation_max)
            {
                return i;
            }
        }
        return Status::no_memory("TCP stream owner pool is exhausted");
    }

    TcpStreamHandle allocate(usize slot, tcp::Endpoint local, std::optional<tcp::Handle> endpoint)
    {
        auto& entry = streams_[slot];
        ++entry.generation;
        entry.used = true;
        entry.local = local;
        entry.endpoint = endpoint;
        entry.family = local.address.family;
        entry.state = TcpSocketState::unconnected;
        entry.automatic = false;
        entry.options = {};
        return {identity_, entry.generation, static_cast<u32>(slot)};
    }

    void apply_output(const auto& entry, bool flush = false)
    {
        if (entry.endpoint && entry.endpoint->kind != tcp::HandleKind::listener)
        {
            auto keep = entry.options.keep;
            keep.enabled = entry.options.keep_alive;
            table_.configure_output(
                *entry.endpoint,
                entry.options.cork,
                entry.options.quick_ack,
                entry.options.user_timeout_ms,
                keep,
                flush
            );
        }
    }

    Table table_;
    const u64 identity_;
    const TcpStreamCapacity capacity_;
    usize closing_{};
    std::array<Stream, stream_capacity> streams_{};
    u64 accept_operation_serial_{};
    TcpWaitObserver observer_{};
    void* original_context_{};
    void (*original_closed_)(void*, const void*, i32, u16){};
};
} // namespace ok::net

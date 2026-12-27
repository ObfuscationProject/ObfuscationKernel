#pragma once
#include <ok/net/native_tcp_stream.hpp>
#include <ok/net/service_gate.hpp>
#include <ok/sched/scheduler.hpp>
#include <ok/sched/wait_queue.hpp>

namespace ok::net
{
struct TcpWaitSnapshot
{
    sched::WaitTicket ticket{};
    TcpStreamHandle stream{};
    sched::WaitCompletion completion{};
    u16 description{sched::invalid_description};
    bool owns_description{};
};

// Real scheduler registrations, serialized with endpoint and descriptor work.
// Copy failure leaves a ready record intact until the caller explicitly finishes.
// Each waiter is enlisted in its endpoint's wait queue; a pass re-evaluates
// readiness only for endpoints whose readiness moved. Descriptor changes,
// lost threads and deadlines are bookkeeping checked on every pass.
struct TcpWaitStats
{
    u64 queued{}, evaluated{}, unqueued{};
};

class TcpStreamWaits final
{
public:
    static constexpr usize capacity = 32;
    using Table = NativeTcpStreamService::Table;
    static constexpr usize queue_count = Table::connection_slots + Table::listener_slots;

    TcpStreamWaits(sched::SchedulerState& scheduler, NativeTcpStreamService& service)
        : scheduler_{scheduler}
        , service_{service}
    {
        status_ = service_.set_wait_observer(
            {this,
             [](void* self, const void* resources, i32 fd, u16 description)
             { static_cast<TcpStreamWaits*>(self)->closed(resources, fd, description); },
             [](void* self, u64 pid) { static_cast<TcpStreamWaits*>(self)->cancel_process(pid); }}
        );
        bound_ = bool(status_);
    }

    TcpStreamWaits(const TcpStreamWaits&) = delete;
    TcpStreamWaits& operator=(const TcpStreamWaits&) = delete;
    TcpStreamWaits(TcpStreamWaits&&) = delete;
    TcpStreamWaits& operator=(TcpStreamWaits&&) = delete;

    ~TcpStreamWaits()
    {
        static_cast<void>(shutdown());
    }

    [[nodiscard]] Status status() const
    {
        return status_;
    }

    [[nodiscard]] TcpWaitStats stats() const
    {
        const ServiceScope service;
        return stats_;
    }

    // Another waiter (poll, select) on a connected stream's readiness: its
    // ticket is no TCP record, so a readiness edge passes it to the foreign
    // notice and drops it; the waiter enlists again when it keeps waiting.
    Status watch(TcpStreamHandle stream, sched::WaitRegistration& registration)
    {
        auto snapshot = service_.snapshot(stream);
        if (!snapshot)
        {
            return snapshot.status();
        }
        if (!snapshot.value().endpoint)
        {
            return Status::not_found("TCP stream has no endpoint to watch");
        }
        auto status = queue(*snapshot.value().endpoint).enlist(registration);
        return status || status.code() == StatusCode::already_exists ? Status{} : status;
    }

    void set_foreign_notice(void* context, void (*notice)(void*, sched::WaitTicket))
    {
        foreign_context_ = context;
        foreign_notice_ = notice;
    }

    // A stream's poll channel (sched::ThreadWaitReason::tcp_stream; spec 4.3):
    // poll() wakes it whenever its endpoint's readiness moved. The top bit
    // keeps it apart from the generation keys of the waits this class arms.
    [[nodiscard]] static constexpr u64 poll_channel_key(tcp::Handle handle)
    {
        const usize index =
            handle.kind == tcp::HandleKind::connection ? handle.slot : Table::connection_slots + handle.slot;
        return (u64{1} << 63) | index;
    }

    // Whether the channel `key` (poll_channel_key) is owed a wake: its slot
    // moved and the wait pass has not visited it yet (spec 4.10).
    [[nodiscard]] bool wake_owed(u64 key) const
    {
        return service_.endpoints().changed_index(static_cast<usize>(key & ~(u64{1} << 63)));
    }

    // Empty for a stream that has no endpoint yet (nothing to wake it).
    [[nodiscard]] std::optional<u64> poll_channel(TcpStreamHandle stream)
    {
        auto snapshot = service_.snapshot(stream);
        if (!snapshot || !snapshot.value().endpoint)
        {
            return std::nullopt;
        }
        return poll_channel_key(*snapshot.value().endpoint);
    }

    [[nodiscard]] usize records() const
    {
        usize count{};
        for (const auto& record : waits_)
        {
            count += record.used;
        }
        return count;
    }

    Result<sched::WaitTicket> arm(u64 pid, i32 fd, u8 interests, std::optional<u64> deadline = {})
    {
        if (!status_)
        {
            return status_;
        }
        if (scheduler_.native_tcp_service() != &service_)
        {
            return Status::denied("TCP wait service is not canonical");
        }
        if (!interests || (interests & ~u8{15}))
        {
            return Status::invalid_argument("TCP wait interests are invalid");
        }
        auto* process = scheduler_.find(pid);
        auto* thread = scheduler_.current_thread();
        if (!process || !thread || thread->owner != pid || scheduler_.current_pid() != pid)
        {
            return Status::denied("TCP wait requires the current canonical thread");
        }
        for (const auto& record : waits_)
        {
            if (record.used && record.ticket.owner == pid && record.ticket.thread == thread->tid)
            {
                return Status::busy("TCP thread already owns an unconsumed wait result");
            }
        }
        Record* record = nullptr;
        for (auto& entry : waits_)
        {
            if (!entry.used)
            {
                record = &entry;
                break;
            }
        }
        if (!record)
        {
            return Status::no_memory("TCP wait record pool is full");
        }
        const auto* slot = process->fd_table().entry(fd);
        const auto* open = slot && slot->used ? scheduler_.open_description(slot->description) : nullptr;
        if (!open || !open->references || !open->native_tcp_handle)
        {
            return Status::bad_descriptor("TCP wait descriptor is unavailable");
        }
        if (open->flags & nonblock)
        {
            return Status::would_block("TCP nonblocking description cannot sleep");
        }
        auto ready = service_.readiness(open->native_tcp_handle);
        if (!ready)
        {
            return ready.status();
        }
        if (deadline && *deadline <= service_.now())
        {
            return Status::would_block("TCP wait deadline has elapsed");
        }
        if (!ready.value().may_wait(ready.value().handle, ready.value().sequence, interests))
        {
            return Status::would_block("TCP wait condition is already ready");
        }
        const auto id = slot->description;
        const auto stream = open->native_tcp_handle;
        if (auto status = scheduler_.retain_description(id); !status)
        {
            return status;
        }
        auto ticket = scheduler_.register_current_wait(sched::ThreadWaitReason::tcp_stream, stream.generation);
        if (!ticket)
        {
            remember(scheduler_.release_description(id));
            return ticket.status();
        }
        *record = {
            true,
            true,
            ticket.value(),
            stream,
            id,
            fd,
            interests,
            ready.value().sequence,
            ready.value().handle,
            deadline,
            sched::WaitCompletion::none
        };
        // No serialized endpoint/descriptor mutation may escape this recheck.
        ready = service_.readiness(stream);
        if (!ready || !ready.value().may_wait(record->endpoint, record->observed, interests))
        {
            complete(*record, sched::WaitCompletion::ready);
        }
        else
        {
            // Without a queue slot the waiter is re-evaluated on every pass.
            record->queued = bool(queue(record->endpoint).enlist(thread->wait_registration));
            add(record->queued ? stats_.queued : stats_.unqueued);
            // The link pass owns completion and checks readiness before timeout.
            constexpr u64 ns_per_ms = 1'000'000;
            if (deadline && *deadline <= ~u64{0} / ns_per_ms)
            {
                static_cast<void>(
                    scheduler_.arm_wait_deadline(record->ticket, *deadline * ns_per_ms, sched::DeadlineAction::probe)
                );
            }
        }
        return ticket.value();
    }

    [[nodiscard]] Result<TcpWaitSnapshot> observe(sched::WaitTicket ticket) const
    {
        const auto* record = find(ticket);
        if (!record)
        {
            return Status::not_found("TCP wait ticket is stale");
        }
        if (record->completion == sched::WaitCompletion::none)
        {
            return Status::would_block("TCP wait remains pending");
        }
        return TcpWaitSnapshot{ticket, record->stream, record->completion, record->description, record->held};
    }

    Status finish(sched::WaitTicket ticket)
    {
        auto* record = find(ticket);
        if (!record)
        {
            return Status::not_found("TCP wait ticket is stale");
        }
        if (record->completion == sched::WaitCompletion::none)
        {
            return Status::busy("TCP wait is still pending");
        }
        const auto detached = *record;
        *record = {};
        return detached.held ? remember(scheduler_.release_description(detached.description)) : Status::success();
    }

    Status cancel(sched::WaitTicket ticket, sched::WaitCompletion cause = sched::WaitCompletion::cancelled)
    {
        if (cause != sched::WaitCompletion::cancelled && cause != sched::WaitCompletion::interrupted)
        {
            return Status::invalid_argument("TCP cancellation cause is invalid");
        }
        auto* record = find(ticket);
        if (!record)
        {
            return Status::not_found("TCP wait ticket is stale");
        }
        if (record->completion != sched::WaitCompletion::none)
        {
            return Status::already_exists("TCP wait has already completed");
        }
        complete(*record, cause);
        return status_;
    }

    // Socket calls can deliver local segments while the link poller sleeps.
    // Publish their readiness edges before the caller can park.
    Status notify_changed(sched::WakeSource source = sched::WakeSource::thread)
    {
        if (!status_)
        {
            return status_;
        }
        service_.endpoints().take_changed(
            [&](tcp::Handle handle)
            {
                scheduler_.wake_waiters(sched::ThreadWaitReason::tcp_stream, poll_channel_key(handle), source);
                queue(handle).notify(
                    [&](sched::WaitTicket ticket)
                    {
                        auto* record = find(ticket);
                        if (!record)
                        {
                            if (foreign_notice_)
                            {
                                foreign_notice_(foreign_context_, ticket);
                            }
                            return true;
                        }
                        return record->completion != sched::WaitCompletion::none || evaluate(*record, source);
                    }
                );
            }
        );
        return status_;
    }

    Status poll(sched::WakeSource source = sched::WakeSource::thread)
    {
        if (auto status = notify_changed(source); !status)
        {
            return status;
        }
        for (auto& record : waits_)
        {
            if (record.used && record.completion == sched::WaitCompletion::none)
            {
                auto* thread = scheduler_.find_thread(record.ticket.owner, record.ticket.thread);
                if (!thread || thread->wait_registration.ticket() != record.ticket)
                {
                    complete(record, sched::WaitCompletion::cancelled);
                    continue;
                }
                if (!thread->wait_registration.active())
                {
                    auto completion = thread->wait_registration.completion();
                    complete(
                        record,
                        completion == sched::WaitCompletion::none ? sched::WaitCompletion::cancelled : completion
                    );
                    continue;
                }
                const auto* open = scheduler_.open_description(record.description);
                if (!open || open->native_tcp_handle != record.stream || (open->flags & nonblock))
                {
                    complete(record, sched::WaitCompletion::ready);
                }
                else if (!record.queued && evaluate(record, source))
                {
                    continue;
                }
                else if (record.deadline && service_.now() >= *record.deadline)
                {
                    complete(record, sched::WaitCompletion::timeout);
                }
            }
        }
        return status_;
    }

    // Exec/exit invalidate the old operation entirely, including completed results.
    void cancel_process(u64 pid)
    {
        for (auto& record : waits_)
        {
            if (record.used && record.ticket.owner == pid)
            {
                complete(record, sched::WaitCompletion::cancelled);
                const auto ticket = record.ticket;
                static_cast<void>(finish(ticket));
            }
        }
    }

    Status shutdown()
    {
        for (auto& record : waits_)
        {
            if (record.used)
            {
                complete(record, sched::WaitCompletion::cancelled);
                const auto ticket = record.ticket;
                static_cast<void>(finish(ticket));
            }
        }
        if (bound_)
        {
            remember(service_.clear_wait_observer(this));
            bound_ = false;
        }
        return status_;
    }

private:
    static constexpr u32 nonblock = 0x0800;

    struct Record
    {
        bool used{}, held{};
        sched::WaitTicket ticket{};
        TcpStreamHandle stream{};
        u16 description{sched::invalid_description};
        i32 fd{};
        u8 interests{};
        u64 observed{};
        tcp::Handle endpoint{};
        std::optional<u64> deadline{};
        sched::WaitCompletion completion{};
        bool queued{};
    };

    Record* find(sched::WaitTicket ticket)
    {
        for (auto& record : waits_)
        {
            if (record.used && record.ticket == ticket)
            {
                return &record;
            }
        }
        return nullptr;
    }

    const Record* find(sched::WaitTicket ticket) const
    {
        return const_cast<TcpStreamWaits*>(this)->find(ticket);
    }

    Status remember(Status status)
    {
        if (!status && status_)
        {
            status_ = status;
        }
        return status;
    }

    static void add(u64& value)
    {
        if (value != ~u64{0})
        {
            ++value;
        }
    }

    sched::WaitQueue<2>& queue(tcp::Handle handle)
    {
        const usize index =
            handle.kind == tcp::HandleKind::connection ? handle.slot : Table::connection_slots + handle.slot;
        return queues_[index < queue_count ? index : 0];
    }

    // Completes the waiter when its condition no longer allows waiting; the
    // source is credited only when the stream became readable, writable or connected.
    bool evaluate(Record& record, sched::WakeSource source)
    {
        add(stats_.evaluated);
        const auto* open = scheduler_.open_description(record.description);
        const auto ready = service_.readiness(record.stream);
        if (open && ready && ready.value().may_wait(record.endpoint, record.observed, record.interests))
        {
            return false;
        }
        const bool received =
            open && ready && (ready.value().readable() || ready.value().writable() || ready.value().connect_complete);
        complete(record, sched::WaitCompletion::ready, received ? source : sched::WakeSource::thread);
        return true;
    }

    void release_pin(Record& record)
    {
        if (!record.held)
        {
            return;
        }
        record.held = false;
        const auto id = record.description;
        record.description = sched::invalid_description;
        remember(scheduler_.release_description(id));
    }

    void complete(
        Record& record,
        sched::WaitCompletion completion,
        sched::WakeSource source = sched::WakeSource::thread
    )
    {
        if (record.completion == sched::WaitCompletion::none)
        {
            auto* thread = scheduler_.find_thread(record.ticket.owner, record.ticket.thread);
            if (completion == sched::WaitCompletion::interrupted)
            {
                if (scheduler_.signal_wait(record.ticket, completion, &completion)
                    == sched::SchedulerState::WaitClaim::stale)
                {
                    remember(Status::fault("TCP interruption lost its exact scheduler ticket"));
                }
            }
            else if (thread && thread->wait_registration.pending(record.ticket))
            {
                if (!scheduler_.complete_wait(record.ticket, completion, source))
                {
                    remember(Status::fault("TCP waiter lost its exact scheduler ticket"));
                }
            }
        }
        record.completion = completion;
        if (completion != sched::WaitCompletion::ready)
        {
            release_pin(record);
        }
    }

    void closed(const void* resources, i32 fd, u16 description)
    {
        for (auto& record : waits_)
        {
            if (record.used && record.fd == fd && record.description == description)
            {
                const auto* process = scheduler_.find(record.ticket.owner);
                if (process && &process->resources() == resources)
                {
                    complete(record, sched::WaitCompletion::cancelled);
                }
            }
        }
    }

    sched::SchedulerState& scheduler_;
    NativeTcpStreamService& service_;
    std::array<Record, capacity> waits_{};
    std::array<sched::WaitQueue<2>, queue_count> queues_{};
    TcpWaitStats stats_{};
    Status status_{};
    bool bound_{true};
    void* foreign_context_{};
    void (*foreign_notice_)(void*, sched::WaitTicket){};
};
} // namespace ok::net

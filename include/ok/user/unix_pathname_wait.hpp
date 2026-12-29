#pragma once
#include "ok/abi/linux_unix_pathname.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"

namespace ok::user::native
{
struct UnixWaitChannel
{
    sched::ThreadWaitReason reason{sched::ThreadWaitReason::none};
    u64 key{};

    [[nodiscard]] constexpr explicit operator bool() const
    {
        return reason != sched::ThreadWaitReason::none;
    }

    [[nodiscard]] constexpr bool operator==(const UnixWaitChannel&) const = default;
};

// What a UNIX socket call that got EAGAIN waits for: a connection (accept), a
// place in the listener's queue (connect), or bytes or room in the stream.
inline UnixWaitChannel unix_wait_channel(
    const sched::SchedulerState& scheduler,
    abi::linux_user::UnixPathCall operation,
    u16 description,
    u64 connect_key
)
{
    using Call = abi::linux_user::UnixPathCall;
    using Reason = sched::ThreadWaitReason;
    const auto* open = scheduler.open_description(description);
    if (!open)
    {
        return {};
    }
    switch (operation)
    {
        case Call::accept:
        case Call::accept4:
            return {Reason::pipe_read, sched::SchedulerState::unix_listener_wait_key(description)};
        case Call::connect:
            return connect_key ? UnixWaitChannel{Reason::pipe_write, connect_key} : UnixWaitChannel{};
        case Call::recvfrom:
        case Call::recvmsg:
            if (open->pipe != sched::invalid_description)
            {
                return {Reason::pipe_read, open->pipe};
            }
            return {};
        case Call::sendto:
        case Call::sendmsg:
            if (open->unix_datagram)
            {
                return connect_key ? UnixWaitChannel{Reason::pipe_write, connect_key - 1} : UnixWaitChannel{};
            }
            if (open->unix_write_pipe != sched::invalid_description)
            {
                return {Reason::pipe_write, open->unix_write_pipe};
            }
            if (open->pipe != sched::invalid_description)
            {
                return {Reason::pipe_write, open->pipe};
            }
            return {};
        default:
            return {};
    }
}

// Runs one immediate UNIX socket call. A blocking one that would wait is
// linked on its channel first and then tried once more, so a commit between
// the two still wakes it (spec 4.3 A3); it then parks (`complete` is false)
// and its frame is dispatched again when the channel changes.
template <typename Run>
i64 run_unix_path_call(
    sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process,
    abi::linux_user::UnixPathCall operation,
    u64 fd,
    bool dontwait,
    bool& complete,
    Run&& run
)
{
    constexpr i64 would_wait = -11; // Generic EAGAIN.
    u64 connect_key{};
    auto result = run(connect_key);
    // A connect may find another listener full each time it looks.
    for (unsigned attempt = 0; attempt < 8 && result == would_wait && !dontwait; ++attempt)
    {
        const auto* slot = process.fd_table().entry(static_cast<i32>(static_cast<u32>(fd)));
        const auto* open = slot && slot->used ? slot->open : nullptr;
        if (!open || (open->flags & posix::o_NONBLOCK))
        {
            return result;
        }
        const auto channel = unix_wait_channel(scheduler, operation, slot->description, connect_key);
        if (!channel)
        {
            return result;
        }
        const auto ticket = scheduler.register_current_wait(channel.reason, channel.key);
        if (!ticket)
        {
            return result;
        }
        if (operation == abi::linux_user::UnixPathCall::connect)
        {
            // A peer can connect this client to a different listener.
            static_cast<void>(scheduler.watch_channel(
                ticket.value(),
                channel.reason,
                sched::SchedulerState::unix_connect_wait_key(slot->description)
            ));
        }
        connect_key = 0;
        result = run(connect_key);
        if (result == would_wait && unix_wait_channel(scheduler, operation, slot->description, connect_key) == channel)
        {
            if (operation == abi::linux_user::UnixPathCall::connect)
            {
                auto& client = scheduler.current_thread()->unix_connect;
                client = {static_cast<i32>(fd), slot->description, slot->installation};
            }
            complete = false;
            return result;
        }
        scheduler.cancel_current_wait(ticket.value());
    }
    return result;
}

inline bool unix_connect_replaced(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    const auto& client = thread.unix_connect;
    if (client.fd < 0)
    {
        return false;
    }
    const auto* slot = process.fd_table().entry(client.fd);
    return !slot || !slot->used || slot->description != client.description || slot->installation != client.installation;
}
} // namespace ok::user::native

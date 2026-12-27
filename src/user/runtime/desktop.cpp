// The Linux desktop ABI (docs/modules/desktop-abi.md): epoll instances,
// eventfd counters, timerfd timers and signalfd masks as descriptors, flock
// and mremap. Their table state is the scheduler's (sched/desktop.inc, under
// ofd_table); epoll_wait runs the common readiness wait (wait.cpp) over an
// instance's registrations.
#include "ok/user/linux_desktop.hpp"
#include "ok/user/linux_record_lock.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
struct DesktopTarget
{
    u16 id{sched::invalid_description};
    const sched::OpenFileDescription* description{};
};

DesktopTarget desktop_target(Kernel& kernel, const sched::ProcessControlBlock& process, i64 fd)
{
    if (fd < 0 || fd >= static_cast<i64>(sched::max_process_fds))
    {
        return {};
    }
    const auto* slot = process.fd_table().entry(static_cast<i32>(fd));
    if (!slot || !slot->used)
    {
        return {};
    }
    const auto* description = kernel.scheduler().open_description(slot->description);
    if (!description || !description->used || !description->references)
    {
        return {};
    }
    return {slot->description, description};
}

} // namespace

// How soon a parked signalfd read re-checks the pending signals: no wake
// channel follows a signal's enqueue (as for poll's channel-less sources).
constexpr u64 signalfd_retry_ns = 10'000'000;

// Readiness of an eventfd (readable with a nonzero counter, writable below its
// maximum), a timerfd (readable with an unread expiration) or a signalfd
// (readable while the polling thread has a selected signal pending). An
// epoll instance is wait.cpp's (nested_epoll_events).
bool desktop_poll_events(Kernel& kernel, PollWait& wait, usize index, u16& events)
{
    const auto description_id = wait.descriptions[index];
    const auto* description = kernel.scheduler().open_description(description_id);
    if (!description || !description->references || !description->desktop)
    {
        return false;
    }
    events = 0;
    switch (description->desktop.kind)
    {
        case sched::DesktopKind::eventfd:
            if (auto ready = kernel.scheduler().eventfd_readiness(description_id); !ready)
            {
                events = OK_POLLERR;
            }
            else
            {
                events = static_cast<u16>(
                    (ready.value().readable ? OK_POLLIN : 0) | (ready.value().writable ? OK_POLLOUT : 0)
                );
            }
            break;
        case sched::DesktopKind::timerfd:
            if (auto now = arch::monotonic_nanoseconds(); !now)
            {
                events = OK_POLLERR;
            }
            else if (auto ready = kernel.scheduler().timerfd_readiness(description_id, now.value()); !ready)
            {
                events = OK_POLLERR;
            }
            else
            {
                wait.watch_timer(ready.value().next);
                if (wait.epoll)
                {
                    wait.reports.epoll_stamp_now[index] = static_cast<u32>(ready.value().stamp);
                }
                events = ready.value().readable ? OK_POLLIN : 0;
            }
            break;
        case sched::DesktopKind::signalfd:
            if (auto mask = kernel.scheduler().signalfd_mask(description_id);
                mask && signalfd_pending(kernel, wait.pid, wait.tid, mask.value()))
            {
                events = OK_POLLIN;
            }
            break;
        default:
            break;
    }
    return true;
}

namespace
{
// One read or write of a desktop descriptor through a kernel buffer: an
// eventfd moves one host-order u64, a timerfd reads its expiration count, a
// signalfd reads whole signalfd_siginfo records; an epoll instance and the
// writes of timerfd and signalfd are EINVAL. A blocking transfer that must
// wait registers the caller's wait and clears `complete`.
i64 desktop_transfer(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const DesktopTarget& target,
    std::span<std::byte> buffer,
    bool writing,
    bool& complete
)
{
    auto& scheduler = kernel.scheduler();
    const bool park = !(target.description->flags & posix::o_NONBLOCK);
    const auto kind = target.description->desktop.kind;
    if (kind == sched::DesktopKind::eventfd)
    {
        if (buffer.size() < sizeof(u64))
        {
            return -22;
        }
        if (writing)
        {
            u64 value{};
            __builtin_memcpy(&value, buffer.data(), sizeof(value));
            const auto status = scheduler.eventfd_write(target.id, value, park);
            if (status.code() == StatusCode::would_block && park)
            {
                complete = false;
            }
            return status ? static_cast<i64>(sizeof(value)) : error(status);
        }
        auto value = scheduler.eventfd_read(target.id, park);
        if (!value)
        {
            if (value.status().code() == StatusCode::would_block && park)
            {
                complete = false;
            }
            return error(value.status());
        }
        const u64 counter = value.value();
        __builtin_memcpy(buffer.data(), &counter, sizeof(counter));
        return sizeof(counter);
    }
    if (kind == sched::DesktopKind::timerfd && !writing)
    {
        if (buffer.size() < sizeof(u64))
        {
            return -22;
        }
        auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return error(now.status());
        }
        u64 wake_at{};
        sched::WaitTicket ticket{};
        auto count = scheduler.timerfd_read(target.id, now.value(), park, wake_at, ticket);
        if (!count)
        {
            if (count.status().code() == StatusCode::would_block && park)
            {
                // Settime wakes the channel; the next expiration is a deadline.
                if (wake_at)
                {
                    static_cast<void>(scheduler.arm_wait_deadline(ticket, wake_at, sched::DeadlineAction::retry));
                }
                complete = false;
            }
            return error(count.status());
        }
        const u64 expirations = count.value();
        __builtin_memcpy(buffer.data(), &expirations, sizeof(expirations));
        return sizeof(expirations);
    }
    if (kind == sched::DesktopKind::signalfd && !writing)
    {
        if (buffer.size() < 128)
        {
            return -22;
        }
        auto* thread = scheduler.current_thread();
        auto mask = scheduler.signalfd_mask(target.id);
        if (!thread || thread->owner != process.pid() || !mask)
        {
            return -22;
        }
        const auto taken = signalfd_take(kernel, process, *thread, mask.value(), buffer);
        if (taken == -11 && park)
        {
            auto registered = scheduler.register_current_wait(
                sched::ThreadWaitReason::device_read,
                sched::signalfd_wait_key(target.description->desktop)
            );
            if (!registered)
            {
                return error(registered.status());
            }
            if (auto now = arch::monotonic_nanoseconds(); now)
            {
                static_cast<void>(scheduler.arm_wait_deadline(
                    registered.value(),
                    now.value() + signalfd_retry_ns,
                    sched::DeadlineAction::retry
                ));
            }
            complete = false;
        }
        return taken;
    }
    return -22;
}
} // namespace

// read and write of a desktop descriptor (both personalities).
bool desktop_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool writing,
    bool& complete,
    i64& result
)
{
    const auto target = desktop_target(kernel, process, static_cast<i64>(a[0]));
    if (!target.description || !target.description->desktop)
    {
        return false;
    }
    auto& space = process.resources().native_space;
    std::array<std::byte, 128 * 8> buffer{};
    const usize length = a[2] < buffer.size() ? a[2] : buffer.size();
    if (length && !uaccess::user_range(space, a[1], length, !writing))
    {
        result = -14;
        return true;
    }
    if (writing && length && !uaccess::copy_from_user(space, buffer.data(), a[1], length < 8 ? length : 8))
    {
        result = -14;
        return true;
    }
    result = desktop_transfer(kernel, process, target, {buffer.data(), length}, writing, complete);
    if (!writing && result > 0 && !uaccess::copy_to_user(space, a[1], buffer.data(), static_cast<usize>(result)))
    {
        result = -14;
    }
    return true;
}

i64 desktop_vector_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    i32 fd,
    std::span<const PipeVector> vectors,
    bool writing,
    bool& complete
)
{
    const auto target = desktop_target(kernel, process, fd);
    if (!target.description || !target.description->desktop)
    {
        return -9;
    }
    auto& space = process.resources().native_space;
    std::array<std::byte, 128 * 8> buffer{};
    usize total = 0;
    for (const auto& vector : vectors)
    {
        if (vector.length && !uaccess::user_range(space, vector.base, vector.length, !writing))
        {
            return -14;
        }
        total += vector.length;
    }
    const usize length = total < buffer.size() ? total : buffer.size();
    if (writing)
    {
        for (usize i = 0, position = 0; i < vectors.size() && position < length; ++i)
        {
            const usize part = vectors[i].length < length - position ? vectors[i].length : length - position;
            if (part && !uaccess::copy_from_user(space, buffer.data() + position, vectors[i].base, part))
            {
                return -14;
            }
            position += part;
        }
    }
    const auto result = desktop_transfer(kernel, process, target, {buffer.data(), length}, writing, complete);
    if (writing || result <= 0)
    {
        return result;
    }
    for (usize i = 0, position = 0; i < vectors.size() && position < static_cast<usize>(result); ++i)
    {
        const usize part = vectors[i].length < static_cast<usize>(result) - position
                               ? vectors[i].length
                               : static_cast<usize>(result) - position;
        if (part && !uaccess::copy_to_user(space, vectors[i].base, buffer.data() + position, part))
        {
            return -14;
        }
        position += part;
    }
    return result;
}

constinit std::array<LockWait, sched::max_thread_slots> lock_waits{};

void cancel_descriptor_waits(Kernel& kernel, sched::ProcessId pid)
{
    cancel_lock_waits(kernel, pid);
    cancel_pipe_read(kernel, pid);
    cancel_pipe_write(kernel, pid);
    cancel_pty_waits(kernel, pid);
}

static sched::PinnedDescription take_lock_pin(sched::SchedulerState& scheduler, u16 id)
{
    return {scheduler, id, scheduler.open_description(id), true};
}

void cancel_lock_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    auto& scheduler = kernel.scheduler();
    auto* process = scheduler.find(pid);
    if (!process)
    {
        return;
    }
    for (auto& slot :
         std::span{lock_waits}.subspan(process->thread_index(process->leader()), sched::max_threads_per_process))
    {
        if (slot.ticket.owner == pid && (!tid || slot.ticket.thread == tid))
        {
            const auto wait = std::exchange(slot, {});
            static_cast<void>(scheduler.complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
            const auto pin = take_lock_pin(scheduler, wait.description);
        }
    }
}

std::optional<i64> resume_lock(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
)
{
    const auto index = process.thread_index(thread);
    if (index >= lock_waits.size() || lock_waits[index].ticket.thread != thread.tid)
    {
        return std::nullopt;
    }
    const auto wait = std::exchange(lock_waits[index], {});
    auto pin = take_lock_pin(kernel.scheduler(), wait.description);
    if (thread.wait_registration.ticket() != wait.ticket
        || thread.wait_registration.completion() != sched::WaitCompletion::ready)
    {
        return -125;
    }
    return blocking_lock(kernel.scheduler(), process, pin, wait.fd, wait.request, wait.flock, complete);
}
} // namespace runtime_detail

i64 desktop_epoll_create(Kernel& kernel, sched::ProcessId pid, bool close_on_exec)
{
    if (!kernel.scheduler().find(pid))
    {
        return -3;
    }
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::epoll);
    if (!handle)
    {
        return error(handle.status());
    }
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, false);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 desktop_epoll_control(Kernel& kernel, sched::ProcessId pid, i32 epfd, u32 operation, i32 fd, u32 events, u64 data)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    const auto epoll = desktop_target(kernel, *process, epfd);
    const auto target = desktop_target(kernel, *process, fd);
    if (!epoll.description || !target.description)
    {
        return -9;
    }
    if (epoll.description->desktop.kind != sched::DesktopKind::epoll || epfd == fd)
    {
        return -22;
    }
    // Linux ep_insert refuses files without poll (regular files and memfds)
    // with EPERM; a watched epoll instance must close no loop (ELOOP).
    if (target.description->native_shared_file)
    {
        return -1;
    }
    if (target.description->node && target.description->node->display_node().kind == fs::DisplayNodeKind::none)
    {
        if (auto metadata = target.description->node->query_metadata();
            metadata
            && (metadata.value().type == fs::NodeType::regular || metadata.value().type == fs::NodeType::directory))
        {
            return -1;
        }
    }
    // EPOLLEXCLUSIVE (wake one of several waiters) is a hint here: every
    // waiter re-evaluates. Linux refuses it with EPOLL_CTL_MOD, on an epoll
    // target and beside EPOLLONESHOT. EPOLLWAKEUP needs a capability Linux
    // silently drops without.
    if (events & 0x10000000u)
    {
        if (operation == 3 || target.description->desktop.kind == sched::DesktopKind::epoll || (events & 0x40000000u))
        {
            return -22;
        }
    }
    const u32 accepted = events & ~(0x20000000u | 0x10000000u);
    const auto status = kernel.scheduler().epoll_control(epoll.id, operation, target.id, fd, accepted, data);
    if (status.code() == StatusCode::too_many_symlinks)
    {
        return -40;
    }
    if (status.code() == StatusCode::not_found)
    {
        return -2;
    }
    if (status.code() == StatusCode::already_exists)
    {
        return -17;
    }
    if (status.code() == StatusCode::no_space)
    {
        return -28;
    }
    return status ? 0 : error(status);
}

i64 desktop_epoll_wait(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 epfd,
    PollRequest timing,
    EpollOutput layout,
    bool& complete
)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    const auto epoll = desktop_target(kernel, *process, epfd);
    if (!epoll.description)
    {
        return -9;
    }
    if (epoll.description->desktop.kind != sched::DesktopKind::epoll)
    {
        return -22;
    }
    if (!layout.capacity || layout.capacity > 0x7fffffffu / 16)
    {
        return -22;
    }
    if (!uaccess::user_range(
            process->resources().native_space,
            timing.output,
            layout.capacity * layout.record_bytes,
            true
        ))
    {
        return -14;
    }
    std::array<sched::EpollEntry, sched::max_epoll_entries> entries{};
    auto count = kernel.scheduler().epoll_registrations(epoll.id, entries);
    if (!count)
    {
        return error(count.status());
    }
    std::array<ok_pollfd, sched::max_epoll_entries> descriptors{};
    std::array<u16, sched::max_epoll_entries> descriptions{};
    std::array<u64, sched::max_epoll_entries> data{};
    std::array<u32, sched::max_epoll_entries> events{};
    std::array<u64, sched::max_epoll_entries> edges{};
    for (usize index = 0; index < count.value(); ++index)
    {
        const auto& entry = entries[index];
        // EPOLLIN/PRI/OUT/RDNORM/RDBAND/WRNORM/WRBAND are poll's bits.
        descriptors[index] = {entry.fd, static_cast<i16>(entry.events & 0x3c7u), 0};
        descriptions[index] = entry.description;
        data[index] = entry.data;
        events[index] = entry.events;
        edges[index] = entry.edge_valid ? (u64{1} << 32) | entry.edge_stamp : 0;
    }
    timing.descriptors = {descriptors.data(), count.value()};
    timing.linux_events = true;
    timing.read_normal = 0x40;   // EPOLLRDNORM
    timing.write_normal = 0x100; // EPOLLWRNORM
    layout.epoll = epoll.id;
    layout.descriptions = {descriptions.data(), count.value()};
    layout.data = {data.data(), count.value()};
    layout.events = {events.data(), count.value()};
    layout.edges = {edges.data(), count.value()};
    timing.epoll = layout;
    return begin_poll(kernel, pid, timing, complete);
}

i64 desktop_eventfd(
    Kernel& kernel,
    sched::ProcessId pid,
    u64 initial,
    bool close_on_exec,
    bool nonblocking,
    bool semaphore
)
{
    if (!kernel.scheduler().find(pid))
    {
        return -3;
    }
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::eventfd, initial, semaphore);
    if (!handle)
    {
        return error(handle.status());
    }
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, nonblocking);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 blocking_lock(
    sched::SchedulerState& scheduler,
    sched::ProcessControlBlock& process,
    sched::PinnedDescription& pin,
    i32 fd,
    sched::RecordLock request,
    u32 flock,
    bool& complete
)
{
    auto* thread = scheduler.current_thread();
    if (!thread || thread->owner != process.pid())
    {
        return -3;
    }
    const auto status = flock ? scheduler.flock(request.key, pin.id(), flock, true)
                              : scheduler.record_lock(request, false, true, &process.resources(), fd, pin.id());
    if (status.code() == StatusCode::would_block)
    {
        const auto ticket = thread->wait_registration.ticket();
        lock_waits[ticket.index] = {ticket, request, fd, pin.take_reference(), flock};
        complete = false;
        return -11;
    }
    if (status.code() == StatusCode::busy)
    {
        return -35;
    }
    if (status.code() == StatusCode::no_memory)
    {
        return -37;
    }
    return status ? 0 : error(status);
}

i64 desktop_flock(Kernel& kernel, sched::ProcessId pid, i32 fd, u32 operation, bool nonblocking, bool& complete)
{
    auto& scheduler = kernel.scheduler();
    auto* process = scheduler.find(pid);
    if (!process)
    {
        return -3;
    }
    auto pin = scheduler.pin_descriptor(process->resources(), fd, true);
    if (!pin)
    {
        return -9;
    }
    if (operation != 1 && operation != 2 && operation != 8)
    {
        return -22;
    }
    const auto key = sched::lock_file_key(pin.id(), *pin.get());
    if (!nonblocking && operation != 8)
    {
        return blocking_lock(scheduler, *process, pin, fd, {.key = key}, operation, complete);
    }
    const auto status = scheduler.flock(key, pin.id(), operation, false);
    if (status.code() == StatusCode::no_memory)
    {
        return -37;
    }
    return status ? 0 : error(status);
}

i64 desktop_timerfd_create(Kernel& kernel, sched::ProcessId pid, i32 clock, bool close_on_exec, bool nonblocking)
{
    if (!kernel.scheduler().find(pid))
    {
        return -3;
    }
    // CLOCK_REALTIME (0), CLOCK_MONOTONIC (1), CLOCK_BOOTTIME (7); the alarm
    // clocks need CAP_WAKE_ALARM (EPERM in Linux without it).
    if (clock == 8 || clock == 9)
    {
        return -1;
    }
    if (clock != 0 && clock != 1 && clock != 7)
    {
        return -22;
    }
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::timerfd, static_cast<u64>(clock));
    if (!handle)
    {
        return error(handle.status());
    }
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, nonblocking);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 desktop_timerfd_settime(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 fd,
    bool absolute,
    u64 value_ns,
    u64 interval_ns,
    u64& old_value_ns,
    u64& old_interval_ns
)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    const auto target = desktop_target(kernel, *process, fd);
    if (!target.description)
    {
        return -9;
    }
    if (target.description->desktop.kind != sched::DesktopKind::timerfd)
    {
        return -22;
    }
    auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        return error(now.status());
    }
    u64 next = 0;
    if (value_ns)
    {
        if (absolute)
        {
            // An absolute CLOCK_REALTIME time needs the wall clock's offset,
            // which this timer does not follow (desktop-abi.md).
            if (kernel.scheduler().desktop_timer_clock(target.id) == 0)
            {
                return -22;
            }
            next = value_ns > now.value() ? value_ns : now.value();
            if (!next)
            {
                next = 1;
            }
        }
        else
        {
            next = now.value() + value_ns;
        }
    }
    auto previous = kernel.scheduler().timerfd_settime(target.id, now.value(), next, interval_ns);
    if (!previous)
    {
        return error(previous.status());
    }
    old_value_ns = previous.value().remaining;
    old_interval_ns = previous.value().interval;
    return 0;
}

i64 desktop_timerfd_gettime(Kernel& kernel, sched::ProcessId pid, i32 fd, u64& value_ns, u64& interval_ns)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    const auto target = desktop_target(kernel, *process, fd);
    if (!target.description)
    {
        return -9;
    }
    if (target.description->desktop.kind != sched::DesktopKind::timerfd)
    {
        return -22;
    }
    auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        return error(now.status());
    }
    auto setting = kernel.scheduler().timerfd_gettime(target.id, now.value());
    if (!setting)
    {
        return error(setting.status());
    }
    value_ns = setting.value().remaining;
    interval_ns = setting.value().interval;
    return 0;
}

i64 desktop_signalfd(
    Kernel& kernel,
    sched::ProcessId pid,
    i32 fd,
    sched::SignalMask mask,
    bool close_on_exec,
    bool nonblocking
)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    if (fd != -1)
    {
        // Linux signalfd4 on an existing signalfd replaces its mask.
        const auto target = desktop_target(kernel, *process, fd);
        if (!target.description)
        {
            return -9;
        }
        if (target.description->desktop.kind != sched::DesktopKind::signalfd)
        {
            return -22;
        }
        const auto status = kernel.scheduler().signalfd_set_mask(target.id, mask);
        return status ? fd : error(status);
    }
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::signalfd);
    if (!handle)
    {
        return error(handle.status());
    }
    auto installed = kernel.posix().install_desktop(handle.value(), close_on_exec, nonblocking);
    if (!installed)
    {
        return error(installed.status());
    }
    const auto target = desktop_target(kernel, *process, installed.value());
    if (!target.description)
    {
        return -9;
    }
    if (auto status = kernel.scheduler().signalfd_set_mask(target.id, mask); !status)
    {
        return error(status);
    }
    return static_cast<i64>(installed.value());
}

i64 desktop_mremap(Kernel& kernel, sched::ProcessId pid, uptr address, usize old_size, usize new_size, bool may_move)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process)
    {
        return -3;
    }
    auto moved = native_mremap(process->resources(), address, old_size, new_size, may_move);
    if (!moved)
    {
        if (moved.status().code() == StatusCode::fault)
        {
            return -14;
        }
        return error(moved.status());
    }
    return static_cast<i64>(moved.value());
}
} // namespace ok::user::native

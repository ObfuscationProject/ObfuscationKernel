// The Linux desktop ABI (docs/modules/desktop-abi.md): epoll instances,
// eventfd counters, timerfd timers and signalfd masks as descriptors, flock
// and mremap. Their table state is the scheduler's (sched/desktop.inc, under
// ofd_table); epoll_wait runs the common readiness wait (wait.cpp) over an
// instance's registrations.
#include "../../fs/inotify.hpp"
#include "../../ipc/mqueue.hpp"
#include "ok/user/linux_desktop.hpp"
#include "ok/user/linux_record_lock.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
Result<sched::TimerfdTime> timerfd_sample(sched::SchedulerState& scheduler, u16 id, bool require_wall)
{
    if (scheduler.desktop_timer_clock(id) == 0)
    {
        auto sample = arch::realtime_sample();
        if (sample)
        {
            const auto time = sample.value().value;
            const auto seconds = time.seconds < 0 ? 0 : static_cast<u64>(time.seconds);
            constexpr u64 second = 1000000000;
            const u64 wall = seconds >= ~u64{0} / second ? ~u64{0} : seconds * second + time.nanoseconds;
            return sched::TimerfdTime{sample.value().monotonic.nanoseconds, wall};
        }
        if (require_wall)
        {
            return sample.status();
        }
    }
    auto mono = arch::monotonic_nanoseconds();
    if (!mono)
    {
        return mono.status();
    }
    return sched::TimerfdTime{mono.value()};
}

namespace
{
struct DesktopTarget
{
    u16 id{sched::invalid_description};
    const sched::OpenFileDescription* description{};
    sched::PinnedDescription pin{};
};

DesktopTarget desktop_target(Kernel& kernel, sched::ProcessControlBlock& process, i64 fd)
{
    if (fd < 0 || fd >= static_cast<i64>(sched::max_process_fds))
    {
        return {};
    }
    auto pin = kernel.scheduler().pin_descriptor(process.resources(), static_cast<i32>(fd), true);
    return {pin.id(), pin.get(), std::move(pin)};
}

} // namespace

// How soon a parked signalfd read re-checks the pending signals: no wake
// channel follows a signal's enqueue (as for poll's channel-less sources).
constexpr u64 signalfd_retry_ns = 10'000'000;

// Readiness of an eventfd (readable with a nonzero counter, writable below its
// maximum), a timerfd (readable with an unread expiration) or a signalfd
// (readable while the polling thread has a selected signal pending). An
// epoll instance is wait.cpp's (nested_epoll_events).
u16 desktop_events(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ThreadId tid,
    u16 description_id,
    sched::DesktopHandle handle,
    std::optional<sched::SchedulerState::TimerfdReadiness>& timer
)
{
    u16 events = 0;
    switch (handle.kind)
    {
        case sched::DesktopKind::mqueue:
            events = sched::mqueue::readiness(handle);
            break;
        case sched::DesktopKind::inotify:
            events = fs::notify::available(handle) ? OK_POLLIN : 0;
            break;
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
            if (auto now = timerfd_sample(kernel.scheduler(), description_id); !now)
            {
                events = OK_POLLERR;
            }
            else if (auto ready = kernel.scheduler().timerfd_readiness(description_id, now.value(), handle); !ready)
            {
                events = OK_POLLERR;
            }
            else
            {
                timer = ready.value();
                events = ready.value().readable ? OK_POLLIN : 0;
            }
            break;
        case sched::DesktopKind::signalfd:
            if (auto mask = kernel.scheduler().signalfd_mask(description_id);
                mask && signalfd_pending(kernel, pid, tid, mask.value()))
            {
                events = OK_POLLIN;
            }
            break;
        default:
            break;
    }
    return events;
}

bool desktop_poll_events(Kernel& kernel, PollWait& wait, usize index, sched::DesktopHandle handle, u16& events)
{
    std::optional<sched::SchedulerState::TimerfdReadiness> timer;
    events = desktop_events(kernel, wait.pid, wait.tid, wait.descriptions[index], handle, timer);
    if (timer)
    {
        wait.watch_timer(timer->next);
        if (wait.epoll)
        {
            wait.reports[index].stamp_now = timer->stamp & ~sched::epoll_edge_valid;
        }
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
        auto now = timerfd_sample(scheduler, target.id);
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
i64 queue_status(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const DesktopTarget& target,
    std::span<const PipeVector> vectors,
    bool writing
)
{
    auto& file = *target.pin.get();
    if (writing)
    {
        return file.writable ? -22 : -9;
    }
    if (!file.readable)
    {
        return -9;
    }
    const sched::DescriptionPositionGuard position(kernel.scheduler().position_lock(&file));
    FixedString<80> line;
    auto field = [&](std::string_view label, u64 value, usize width)
    {
        static_cast<void>(line.append(label));
        char digits[20];
        usize size{};
        do
        {
            digits[size++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value);
        for (usize i = size; i; --i)
        {
            static_cast<void>(line.append(digits[i - 1]));
        }
        for (usize i = size; i < width; ++i)
        {
            static_cast<void>(line.append(' '));
        }
    };
    {
        const sched::mqueue::Lock::Guard hold(sched::mqueue::lock);
        auto* q = sched::mqueue::find(file.desktop);
        if (!q)
        {
            return -9;
        }
        field("QSIZE:", q->bytes, 10);
        field(" NOTIFY:", q->registration.notify, 5);
        field(" SIGNO:", q->registration.signal, 5);
        field(" NOTIFY_PID:", q->registration.subscriber, 6);
    }
    static_cast<void>(line.append('\n'));
    usize done{};
    for (const auto& v : vectors)
    {
        if (file.offset >= line.size())
        {
            break;
        }
        const auto length = std::min(line.size() - file.offset, v.length);
        if (length
            && !uaccess::copy_to_user(
                process.resources().native_space,
                v.base,
                line.view().data() + file.offset,
                length
            ))
        {
            return done ? static_cast<i64>(done) : -14;
        }
        done += length;
        file.set_position(file.offset + length);
    }
    return done;
}

i64 inotify_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const DesktopTarget& target,
    std::span<const PipeVector> vectors,
    usize length,
    bool& complete
)
{
    usize index = 0, offset = 0;
    const bool blocking = !(target.description->flags & posix::o_NONBLOCK);
    auto result = fs::notify::read(
        target.description->desktop,
        length,
        [&](u64 key)
        {
            if (!blocking)
            {
                return Status::success();
            }
            auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::device_read, key);
            if (ticket)
            {
                complete = false;
            }
            return ticket.status();
        },
        [&](const std::byte* data, usize count)
        {
            while (count)
            {
                if (index == vectors.size())
                {
                    return false;
                }
                const auto& vector = vectors[index];
                const auto part = count < vector.length - offset ? count : vector.length - offset;
                if (part
                    && (vector.base + offset < vector.base
                        || !uaccess::copy_to_user(process.resources().native_space, vector.base + offset, data, part)))
                {
                    return false;
                }
                data += part;
                count -= part;
                offset += part;
                if (offset == vector.length)
                {
                    ++index;
                    offset = 0;
                }
            }
            return true;
        }
    );
    return result ? static_cast<i64>(result.value()) : error(result.status());
}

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
    if (target.description->desktop.kind == sched::DesktopKind::mqueue)
    {
        const PipeVector vector{a[1], a[2]};
        result = queue_status(kernel, process, target, {&vector, 1}, writing);
        return true;
    }
    if (target.description->desktop.kind == sched::DesktopKind::inotify)
    {
        const PipeVector vector{a[1], a[2]};
        result = writing ? -9 : inotify_read(kernel, process, target, {&vector, 1}, a[2], complete);
        return true;
    }
    // Check the caller's count before bounding the scratch transfer.
    if (writing && target.description->desktop.kind == sched::DesktopKind::eventfd && a[2] != sizeof(u64))
    {
        result = -22;
        return true;
    }
    auto& space = process.resources().native_space;
    std::array<std::byte, 128 * 8> buffer{};
    const auto limit = target.description->desktop.kind == sched::DesktopKind::signalfd ? buffer.size() : sizeof(u64);
    const usize length = a[2] < limit ? a[2] : limit;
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
    if (target.description->desktop.kind == sched::DesktopKind::mqueue)
    {
        return queue_status(kernel, process, target, vectors, writing);
    }
    if (target.description->desktop.kind == sched::DesktopKind::inotify)
    {
        usize total = 0; // The dispatcher bounded the vectors and their sum; records fault as they are copied.
        for (const auto& vector : vectors)
        {
            total += vector.length;
        }
        return writing ? -9 : inotify_read(kernel, process, target, vectors, total, complete);
    }
    auto& space = process.resources().native_space;
    std::array<std::byte, 128 * 8> buffer{};
    const auto limit = target.description->desktop.kind == sched::DesktopKind::signalfd ? buffer.size() : sizeof(u64);
    usize length = 0;
    for (const auto& vector : vectors)
    {
        const auto part = vector.length < limit - length ? vector.length : limit - length;
        if (part && !uaccess::user_range(space, vector.base, part, !writing))
        {
            return -14;
        }
        length += part;
    }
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

constinit ThreadTable<LockWait> lock_waits{};

void cancel_descriptor_waits(Kernel& kernel, sched::ProcessId pid)
{
    cancel_file_requests(kernel, pid);
    cancel_lock_waits(kernel, pid);
    sysv_cancel(pid);
    cancel_queue_waits(kernel, pid);
    cancel_pipe_waits(kernel, pid);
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
    for (auto& slot : lock_waits.block(process->process_slot()))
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
    // Linux ep_insert refuses files without poll (regular files, memfds and
    // devices such as /dev/null) with EPERM; a watched epoll instance must close no loop (ELOOP).
    if (target.description->native_shared_file)
    {
        return -1;
    }
    if (target.description->node && target.description->node->display_node().kind == fs::DisplayNodeKind::none)
    {
        const auto& file = *target.description;
        const bool waits = file.pty_endpoint || file.console || file.input_console || file.module_file
                           || file.desktop.kind != sched::DesktopKind::none;
        if (auto metadata = file.node->query_metadata();
            metadata
            && (metadata.value().type == fs::NodeType::regular || metadata.value().type == fs::NodeType::directory
                || (metadata.value().type == fs::NodeType::device && !waits)))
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
    const auto status = [&]
    {
        if (target.description->native_tcp_handle && operation != 2)
        {
            const net::ServiceScope net;
            const auto channel = kernel.native_tcp_waits().poll_channel(target.description->native_tcp_handle);
            return kernel.scheduler()
                .epoll_control(epoll.id, operation, target.id, fd, accepted, data, channel.value_or(0));
        }
        return kernel.scheduler().epoll_control(epoll.id, operation, target.id, fd, accepted, data);
    }();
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
    auto epoll = desktop_target(kernel, *process, epfd);
    if (!epoll.description)
    {
        return -9;
    }
    if (epoll.description->desktop.kind != sched::DesktopKind::epoll)
    {
        return -22;
    }
    if (!layout.capacity || !layout.record_bytes || layout.capacity > 0x7fffffffu / layout.record_bytes)
    {
        return -22;
    }
    if (!uaccess::user_bounds(timing.output, layout.capacity * layout.record_bytes))
    {
        return -14;
    }
    timing.linux_events = true;
    timing.read_normal = 0x40;   // EPOLLRDNORM
    timing.write_normal = 0x100; // EPOLLWRNORM
    layout.epoll = epoll.id;
    timing.epoll = layout;
    return begin_epoll(kernel, pid, timing, complete, epoll.pin);
}

i64 inotify_init(Kernel& kernel, u32 uid, bool big, bool close_on_exec, bool nonblocking)
{
    auto& scheduler = kernel.scheduler();
    const fs::notify::Waker waker{
        &scheduler,
        [](void* owner, u64 key)
        { static_cast<sched::SchedulerState*>(owner)->wake_waiters(sched::ThreadWaitReason::device_read, key); },
        &scheduler.owed_wakes()
    };
    auto handle = fs::notify::create(scheduler.file_pages(), waker, uid, big);
    if (!handle)
    {
        return error(handle.status());
    }
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, nonblocking);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 inotify_watch(Kernel& kernel, i32 fd, uptr address, u32 mask, bool remove)
{
    namespace n = fs::notify;
    auto pin = kernel.posix().pin(fd);
    if (!pin)
    {
        return -9;
    }
    if (pin->desktop.kind != sched::DesktopKind::inotify)
    {
        return -22;
    }
    if (remove)
    {
        n::Batch batch;
        auto status = batch.remove(pin->desktop, static_cast<i32>(address));
        return status ? 0 : error(status);
    }
    if (!n::valid(mask))
    {
        return -22;
    }
    auto* process = kernel.scheduler().find(kernel.posix().getpid());
    if (!process)
    {
        return -3;
    }
    PathString path;
    if (auto status = uaccess::copy_pathname(process->resources().native_space, address, path); !status)
    {
        return error(status);
    }
    const auto policy = mask & n::dont_follow ? fs::FinalComponent::no_follow : fs::FinalComponent::follow;
    for (;;)
    {
        u64 sequence;
        {
            const n::Lock::Guard hold(n::lock);
            sequence = n::detach_sequence;
        }
        auto held = kernel.posix().resolve_node(posix::at_FDCWD, path.view(), policy);
        if (!held)
        {
            return error(held.status());
        }
        auto* node = held.value().node();
        auto info = node->query_metadata();
        if (!info)
        {
            return error(info.status());
        }
        if ((mask & n::onlydir) && info.value().type != fs::NodeType::directory)
        {
            return -20;
        }
        if (auto status = fs::require_access(info.value(), kernel.posix().credentials(), fs::access_read); !status)
        {
            return error(status);
        }
        auto added = n::add(
            pin->desktop,
            n::identify(*node, info.value()),
            &kernel.vfs(),
            held.value().handle().mount_id,
            mask,
            sequence,
            info.value().attributes.inode != 0
        );
        if (added.status().code() == StatusCode::busy)
        {
            continue;
        }
        return added ? added.value() : error(added.status());
    }
}

usize inotify_bytes(u16 slot, u32 generation)
{
    return fs::notify::available({sched::DesktopKind::inotify, slot, generation});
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
    const bool realtime = absolute && value_ns && kernel.scheduler().desktop_timer_clock(target.id) == 0;
    auto now = timerfd_sample(kernel.scheduler(), target.id, realtime);
    if (!now)
    {
        return error(now.status());
    }
    const auto mono = now.value().monotonic;
    u64 next = value_ns;
    if (value_ns && !absolute)
    {
        next = value_ns > ~u64{0} - mono ? ~u64{0} : mono + value_ns;
    }
    auto previous = kernel.scheduler().timerfd_settime(target.id, now.value(), next, interval_ns, realtime);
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
    auto now = timerfd_sample(kernel.scheduler(), target.id);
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
    auto moved = native_mremap(
        process->resources(),
        address,
        old_size,
        new_size,
        may_move,
        process->credential_word(sched::ProcessControlBlock::CredentialWord::euid) == 0
    );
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

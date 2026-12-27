#pragma once

#include "../../fs/split_sync.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/user/linux_file_io.hpp"
#include "private.hpp"

namespace ok::user::native::runtime_detail
{
namespace file_io
{
enum class Kind : u8
{
    sequential,
    positioned,
    linux_positioned,
    seek,
    linux_seek,
    wide_seek
};

struct Call
{
    Kind kind{};
    bool writing{};
    uptr address{};
    usize size{};
    u64 offset{}, limit{};
    PipeVectors vectors{};
    lu::Call seek{};
};

// Only the CPU running the thread (or its quiescer) changes the cursor.
// The list publishes immutable ownership keys, never a stack or CPU binding.
struct Request
{
    sched::ThreadRef caller{};
    i32 fd{};
    u16 description{sched::invalid_description};
    u64 writer{};
    bool position{}, owns{}, contested{}, unlocked{};
    Request* next{};
    sched::WaitTicket ticket{};
    fs::SyncTicket sync{};
    Call call{};
    linux_file_io::Progress progress{};

    u64 channel() const
    {
        return 0x5300000000000000ULL | caller.tid;
    }
};

inline constinit std::array<Request, sched::max_thread_slots> requests{};
using Lock = smp::FineLock<smp::LockRank{47}>;
inline constinit Lock lock{};
inline constinit Request* owners{};

inline Status wait_for(sched::SchedulerState& scheduler, Request& owner, sched::WaitTicket& ticket)
{
    auto armed = scheduler.register_current_wait(sched::ThreadWaitReason::device_read, owner.channel());
    if (!armed)
    {
        return armed.status();
    }
    owner.contested = true;
    ticket = armed.value();
    return {};
}

inline Status acquire(sched::SchedulerState& scheduler, Request& request)
{
    if (request.owns)
    {
        return {};
    }
    const Lock::Guard guard(lock);
    // Acquire both or neither. A waiter never blocks the owner it needs.
    for (auto* other = owners; other; other = other->next)
    {
        if ((request.position && other->position && other->description == request.description)
            || (request.writer && request.writer == other->writer))
        {
            return wait_for(scheduler, *other, request.ticket);
        }
    }
    request.next = owners;
    owners = &request;
    request.owns = true;
    return {};
}

inline void release(sched::SchedulerState& scheduler, Request& request)
{
    if (request.sync.mount)
    {
        static_cast<void>(request.sync.poll(true));
    }
    if (request.owns)
    {
        const Lock::Guard guard(lock);
        auto** link = &owners;
        while (*link != &request)
        {
            link = &(*link)->next;
        }
        *link = request.next;
    }
    if (request.contested)
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, request.channel());
    }
    const auto id = request.description;
    request = {};
    static_cast<void>(scheduler.release_description(id));
}

inline bool work_due(sched::SchedulerState& scheduler, u64 now)
{
    // An expired sleeper needs a housekeeping pass before it can be picked.
#if defined(OK_KERNEL_FREESTANDING)
    if (interrupt::platform_irq_pending())
    {
        return true;
    }
#endif
    return scheduler.has_peer(smp::current_cpu()) || scheduler.earliest_deadline() <= now;
}

inline bool sync_slice(u64 start)
{
    const auto now = arch::monotonic_nanoseconds();
    return now && now.value() - start >= 2'000'000 && runtime_kernel
           && work_due(runtime_kernel->scheduler(), now.value());
}

inline i64 sync_result(Status status, bool persistent)
{
    if (status)
    {
        return 0;
    }
    return persistent && status.code() == StatusCode::unsupported ? -95 : error(status);
}

inline i64 park_sync(sched::SchedulerState& scheduler, Request& request, bool& complete)
{
    if (request.sync.waiting)
    {
        auto now = arch::monotonic_nanoseconds();
        if (now)
        {
            auto ticket = scheduler.register_current_wait(sched::ThreadWaitReason::vfs_operation, request.sync.serial);
            if (ticket)
            {
                request.ticket = ticket.value();
                if (!scheduler.arm_wait_deadline(request.ticket, now.value() + 1'000'000, sched::DeadlineAction::retry))
                {
                    static_cast<void>(scheduler.complete_wait(request.ticket, sched::WaitCompletion::ready));
                }
            }
        }
    }
    complete = false;
    return 0;
}

inline i64 sync(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    i32 fd,
    bool persistent,
    bool& complete
)
{
    auto& service = kernel.posix();
    auto& scheduler = kernel.scheduler();
    const auto pin = service.pin(fd);
    const posix::PosixService::FileBinding binding(service, fd, &pin);
    const auto invoke = [&] { return persistent ? service.sync_persistent(fd) : service.fsync(fd); };
    if (!pin || !pin->node)
    {
        return sync_result(invoke(), persistent);
    }
    auto& request = requests[process.thread_index(thread)];
    if (request.caller.tid)
    {
        return -16;
    }
    if (auto status = scheduler.retain_description(pin.id()); !status)
    {
        return error(status);
    }
    request.caller = {process.pid(), thread.tid};
    request.description = pin.id();
    if (const auto now = arch::monotonic_nanoseconds(); now)
    {
        request.sync.started = now.value();
        request.sync.yield = sync_slice;
    }
    const auto status = [&]
    {
        const fs::SyncScope scope(pin->node, request.sync);
        return invoke();
    }();
    if (request.sync.mount)
    {
        return park_sync(scheduler, request, complete);
    }
    release(scheduler, request);
    return sync_result(status, persistent);
}

struct Slice
{
    sched::SchedulerState& scheduler;
    Request& request;
    linux_file_io::Progress& progress{request.progress};
    Result<u64> start{arch::monotonic_nanoseconds()};
    bool yielded{};

    bool stop()
    {
        if (scheduler.exit_pending(request.caller.pid))
        {
            return true;
        }
        if (scheduler.frozen(request.caller.pid))
        {
            yielded = true;
            return true;
        }
        const auto now = arch::monotonic_nanoseconds();
        if (start && now && now.value() - start.value() < 2'000'000)
        {
            return false;
        }
        yielded = work_due(scheduler, now ? now.value() : 0);
        return yielded;
    }
};

template <lu::Profile Profile = lu::configured_native_profile()>
i64 run(Kernel& kernel, sched::ProcessControlBlock& process, Request& request, bool& complete)
{
    auto& scheduler = kernel.scheduler();
    if (const auto status = acquire(scheduler, request); !status)
    {
        release(scheduler, request);
        return error(status);
    }
    if (request.ticket.thread)
    {
        complete = false;
        return 0;
    }
    const auto fd = request.fd;
    const auto& call = request.call;
    auto* open = scheduler.open_description(request.description);
    linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, open};
    Slice slice{scheduler, request};
    bool blocked{};
    const auto transfer = [&]() -> i64
    {
        using Policy = posix::PositionedWritePolicy;
        switch (call.kind)
        {
            case Kind::sequential:
                if (call.vectors.count)
                {
                    return linux_file_io::vectored_rw(
                        access,
                        call.writing,
                        fd,
                        std::span<const PipeVector>{call.vectors.entries.data(), call.vectors.count},
                        blocked,
                        slice
                    );
                }
                return linux_file_io::regular_rw(access, call.writing, fd, call.address, call.size, blocked, slice);
            case Kind::positioned:
                return linux_file_io::positioned_rw<
                    Policy::native>(access, call.writing, fd, call.address, call.size, call.offset, call.limit, slice);
            case Kind::linux_positioned:
                return linux_file_io::positioned_rw<Policy::linux_append>(
                    access,
                    call.writing,
                    fd,
                    call.address,
                    call.size,
                    call.offset,
                    call.limit,
                    slice
                );
            default:
                break;
        }
        const sched::PinnedDescription pin{scheduler, request.description, open, false};
        const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pin);
        if (call.kind == Kind::seek)
        {
            const auto result =
                kernel.posix().seek(fd, static_cast<i64>(call.offset), static_cast<posix::SeekWhence>(call.limit));
            return result ? static_cast<i64>(result.value()) : error(result.status());
        }
        return linux_file_io::linux_lseek<Profile>(access, call.kind == Kind::wide_seek, call.seek);
    };
    const i64 result = transfer();
    if (slice.yielded)
    {
        complete = false;
        return 0;
    }
    release(scheduler, request);
    if (blocked && scheduler.current_thread()->state == sched::ProcessState::blocked)
    {
        complete = false;
    }
    return result;
}

template <lu::Profile Profile = lu::configured_native_profile()>
i64 begin(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& pin,
    i32 fd,
    const Call& call,
    bool& complete
)
{
    auto& scheduler = kernel.scheduler();
    auto* thread = scheduler.current_thread();
    if (!thread || thread->owner != process.pid() || !pin)
    {
        return -9;
    }
    auto& request = requests[process.thread_index(*thread)];
    if (request.caller.tid)
    {
        return -16;
    }
    if (auto status = scheduler.retain_description(pin.id()); !status)
    {
        return error(status);
    }
    request.caller = {process.pid(), thread->tid};
    request.description = pin.id();
    request.fd = fd;
    request.call = call;
    request.position = call.kind != Kind::positioned && call.kind != Kind::linux_positioned;
    request.writer = call.writing ? sched::lock_file_key(pin.id(), *pin.get()) : 0;
    return run<Profile>(kernel, process, request, complete);
}

template <lu::Profile Profile>
i64 linux_offset(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& pin,
    i32 fd,
    const lu::Call& call,
    bool seek,
    bool wide,
    bool writing,
    bool& complete
)
{
    linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, pin.get()};
    if (seek)
    {
        if (!pin || (!pin->node && !pin->native_shared_file))
        {
            return linux_file_io::linux_lseek<Profile>(access, wide, call);
        }
        return begin<Profile>(
            kernel,
            process,
            pin,
            fd,
            {.kind = wide ? Kind::wide_seek : Kind::linux_seek, .seek = call},
            complete
        );
    }
    return linux_file_io::linux_positioned_io<Profile>(
        access,
        writing,
        call,
        [&](i32, uptr address, usize size, u64 offset, u64 limit)
        {
            return begin<Profile>(
                kernel,
                process,
                pin,
                fd,
                {Kind::linux_positioned, writing, address, size, offset, limit},
                complete
            );
        }
    );
}

inline i64 resume(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    Request& request,
    bool& complete
)
{
    if (request.caller != sched::ThreadRef{process.pid(), thread.tid}
        || (request.ticket.thread
            && (thread.wait_registration.ticket() != request.ticket
                || thread.wait_registration.completion() != sched::WaitCompletion::ready)))
    {
        release(kernel.scheduler(), request);
        return -125;
    }
    request.ticket = {};
    if (request.sync.mount)
    {
        const auto now = arch::monotonic_nanoseconds();
        if (now)
        {
            request.sync.started = now.value();
        }
        const auto status = request.sync.poll();
        if (request.sync.mount)
        {
            return park_sync(kernel.scheduler(), request, complete);
        }
        release(kernel.scheduler(), request);
        return sync_result(status, false);
    }
    return run(kernel, process, request, complete);
}
} // namespace file_io
} // namespace ok::user::native::runtime_detail

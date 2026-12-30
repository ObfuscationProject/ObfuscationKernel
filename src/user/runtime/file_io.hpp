#pragma once

#include "../../fs/inotify.hpp"
#include "../../fs/mapped_file.hpp"
#include "../../fs/split_sync.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/user/linux_file_io.hpp"
#include "ok/user/linux_record_lock.hpp"
#include "private.hpp"

#include <new>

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
    wide_seek,
    sync,
    sync_persistent,
    truncate,
    ftruncate,
    relative_lock,
    fifo,
    copy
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
    std::array<u8, 36> record{};
    linux_file_io::FileCopy copy{};
    u32 vector_flags{};

    bool syncing() const
    {
        return kind == Kind::sync || kind == Kind::sync_persistent;
    }
};

struct Creation
{
    SavedPath path;
    u32 flags, mode;
    u64 maximum;
};

// Only the CPU running the thread (or its quiescer) changes the cursor.
// The list publishes immutable ownership keys, never a stack or CPU binding.
struct Request
{
    sched::ThreadRef caller{};
    u32 index{};
    i32 fd{};
    u16 description{sched::invalid_description};
    u16 source{sched::invalid_description}; // A copy reads this one.
    u64 writer{};
    bool borrowed{}, creating{}, admitted{}, position{}, source_position{}, owns{}, contested{}, unlocked{};
    Request* next{};
    Request* polling_next{};
    sched::WaitTicket ticket{};
    sched::ThreadWaitReason stream_wait{};
    fs::SyncTicket sync{};
    posix::PosixService::Truncation truncation{};

    // Only a missing target needs the pathname across an exec drain.
    union
    {
        Call call{};
        Creation creation;
    };

    linux_file_io::Progress progress{};
    usize counted{}; // The progress that sync.joins counts from.

    void target_truncation(sched::SchedulerState& scheduler, usize size)
    {
        if (creating)
        {
            creation.path.clear();
            creating = false;
        }
        ::new (&call) Call{.kind = Kind::truncate, .size = size};
        description = truncation.description;
        if (truncation.slot && scheduler.open_description(description)->pipe != sched::invalid_description)
        {
            call.kind = Kind::fifo;
            return;
        }
        writer = truncation.node ? sched::lock_file_key(0, {.node = truncation.node})
                                 : sched::lock_file_key(description, *scheduler.open_description(description));
    }

    bool positions(u16 id) const
    {
        return (position && description == id) || (source_position && source == id);
    }

    u64 channel() const
    {
        return 0x5300000000000000ULL | caller.tid;
    }
};

inline constinit ThreadTable<Request> requests{};
using Lock = smp::FineLock<smp::LockRank::file_requests>;
inline constinit Lock lock{};
inline constinit Request* owners{};
inline constinit std::array<std::atomic<u32>, sched::max_processes> readers{};
inline constinit ThreadTable<std::atomic<u32>> active{};
inline constinit std::array<std::atomic<u32>, sched::max_processes> stops{};

// Only a quiescer changes admission. Existing owners and contenders can drain.
inline constinit std::array<bool, sched::max_processes> exec_drain{};

inline u64 exec_channel(const sched::ProcessControlBlock& process)
{
    return 0x5400000000000000ULL | process.pid();
}

inline void end_drain(sched::SchedulerState& scheduler, const sched::ProcessControlBlock& process)
{
    if (std::exchange(exec_drain[process.process_slot()], false))
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, exec_channel(process));
    }
}

inline auto& stop_signal(const Request& request)
{
    return stops[request.index / sched::max_threads_per_process];
}

inline void publish(Request& request, sched::ThreadRef caller, u32 index)
{
    request.caller = caller;
    request.index = index;
    active[request.index].store(1, std::memory_order_release);
}

inline Status wait_for(sched::SchedulerState& scheduler, Request& owner, sched::WaitTicket& ticket)
{
    auto armed = scheduler.register_current_wait(
        sched::ThreadWaitReason::device_read,
        owner.channel(),
        sched::WaitClass::deferred
    );
    if (!armed)
    {
        return armed.status();
    }
    owner.contested = true;
    ticket = armed.value();
    return {};
}

inline Status acquire(sched::SchedulerState& scheduler, Request& request, bool queue = true)
{
    if (request.owns)
    {
        return {};
    }
    const Lock::Guard guard(lock);
    if (stop_signal(request).load(std::memory_order_relaxed))
    {
        return {};
    }
    if (!request.position && !request.source_position && !request.writer)
    {
        // Stop still has to see a reader, but it conflicts with no position.
        request.next = owners;
        owners = &request;
        request.owns = true;
        return {};
    }
    // Queue both claims together. Only older conflicts can block us.
    auto** link = &owners;
    Request* predecessor{};
    while (*link && *link != &request)
    {
        auto* other = *link;
        if ((request.position && other->positions(request.description))
            || (request.source_position && other->positions(request.source))
            || (request.writer && request.writer == other->writer))
        {
            predecessor = other;
        }
        link = &other->next;
    }
    if (predecessor && !queue)
    {
        return {};
    }
    *link = &request;
    if (predecessor)
    {
        return wait_for(scheduler, *predecessor, request.ticket);
    }
    request.owns = true;
    return {};
}

inline u64 unlink(Request& request)
{
    auto** link = &owners;
    while (*link && *link != &request)
    {
        link = &(*link)->next;
    }
    if (*link)
    {
        *link = request.next;
        request.next = nullptr;
    }
    return std::exchange(request.contested, false) ? request.channel() : 0;
}

// Close admission before checking owners. Stopped contenders must not
// reserve their place ahead of a process that could continue them.
inline bool prepare_stop(sched::SchedulerState& scheduler, sched::ProcessControlBlock& process, u32 signal)
{
    std::array<u64, sched::max_threads_per_process> channels{};
    usize count{};
    bool ready = true;
    {
        const Lock::Guard guard(lock);
        stops[process.process_slot()].store(signal, std::memory_order_seq_cst);
        ready = !readers[process.process_slot()].load(std::memory_order_seq_cst);
        scheduler.post_group_work(process);
        for (auto* item = owners; item;)
        {
            auto* next = item->next;
            if (item->caller.pid == process.pid())
            {
                if (item->owns)
                {
                    ready = false;
                }
                else if (const auto channel = unlink(*item))
                {
                    channels[count++] = channel;
                }
            }
            item = next;
        }
    }
    for (usize i = 0; i < count; ++i)
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, channels[i]);
    }
    return ready;
}

inline void drop_claims(sched::SchedulerState& scheduler, Request& request)
{
    u64 channel{};
    {
        const Lock::Guard guard(lock);
        channel = unlink(request);
    }
    if (channel)
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, channel);
    }
}

inline void unpublish(Request& request)
{
    auto index = request.index;
    if (request.creating)
    {
        request.creation.path.clear();
    }
    request = {};
    active[index].store(0, std::memory_order_release);
}

// Only registered waits are visible to the step poller. Removal precedes
// ticket reuse and the last description release, including on group exit.
using PollGate = smp::ServingGate<smp::LockRank::storage_poll>;
inline constinit PollGate poll_gate{};
inline constinit Request* polling{};
inline constinit std::atomic<bool> poll_pending{};

inline bool complete_storage(sched::SchedulerState& scheduler, Request& request)
{
    const auto& sync = request.sync;
    if (!sync.ready(sync.mount, sync.serial, sync.request))
    {
        return false;
    }
    static_cast<void>(scheduler.complete_wait(request.ticket, sched::WaitCompletion::ready));
    return true;
}

inline void poll_storage(sched::SchedulerState& scheduler)
{
    if (!poll_pending.load(std::memory_order_acquire) || !poll_gate.try_enter())
    {
        return;
    }
#ifdef OK_SERVICE_POINT
    OK_SERVICE_POINT(storage);
#endif
    auto** link = &polling;
    while (auto* item = *link)
    {
        if (complete_storage(scheduler, *item))
        {
            *link = std::exchange(item->polling_next, nullptr);
        }
        else
        {
            link = &item->polling_next;
        }
    }
    poll_pending.store(polling != nullptr, std::memory_order_release);
    poll_gate.leave();
}

inline void watch(sched::SchedulerState& scheduler, Request& request)
{
    const PollGate::Guard guard(poll_gate);
    request.polling_next = polling;
    polling = &request;
    // Completion may have beaten wait registration.
    if (complete_storage(scheduler, request))
    {
        polling = std::exchange(request.polling_next, nullptr);
    }
    else
    {
        poll_pending.store(true, std::memory_order_release);
        smp::return_work[0].post();
    }
}

inline void unwatch(Request& request)
{
    if (request.sync.mount && request.ticket.thread)
    {
        const PollGate::Guard guard(poll_gate);
        auto** link = &polling;
        while (*link && *link != &request)
        {
            link = &(*link)->polling_next;
        }
        if (*link)
        {
            *link = std::exchange(request.polling_next, nullptr);
            poll_pending.store(polling != nullptr, std::memory_order_release);
        }
    }
}

inline void publish_write(sched::SchedulerState& scheduler, Request& request)
{
    const auto& sync = request.sync;
    if (request.call.kind == Kind::sequential || (request.call.kind == Kind::copy && !request.call.copy.target_placed))
    {
        auto* open = scheduler.open_description(request.description);
        const sched::DescriptionPositionGuard position(scheduler.position_lock(open));
        open->set_position(sync.offset + sync.accepted);
    }
    if (sync.accepted)
    {
        fs::notify::io(*scheduler.open_description(request.description), fs::notify::modify);
    }
    request.progress.done += sync.accepted;
}

inline void release(sched::SchedulerState& scheduler, Request& request)
{
    unwatch(request);
    if (request.sync.mount && !request.sync.retry && request.sync.poll(true))
    {
        if (request.sync.length)
        {
            publish_write(scheduler, request);
        }
        else if (request.sync.mutation)
        {
            // A cancelled opener can still have committed the truncate.
            if (request.truncation.node)
            {
                fs::notify::report(request.truncation.alias, fs::notify::modify);
            }
            else if (request.description != sched::invalid_description)
            {
                fs::notify::io(*scheduler.open_description(request.description), fs::notify::modify);
            }
        }
    }
    if (request.source != sched::invalid_description)
    {
        // Before the claims go: the next owner starts at the new position.
        auto* source = scheduler.open_description(request.source);
        linux_file_io::settle_source(
            scheduler.position_lock(source),
            *source,
            request.call.copy,
            request.progress.done
        );
    }
    drop_claims(scheduler, request);
    auto& pending = request.truncation;
    if (pending.create_from && pending.create_from->node)
    {
        static_cast<void>(pending.create_from->node->release());
    }
    if (pending.slot)
    {
        scheduler.cancel_descriptor_slot(scheduler.find(request.caller.pid)->resources(), pending.slot);
    }
    fs::notify::unfollow(pending.alias);
    if (pending.node)
    {
        static_cast<void>(pending.node->release());
    }
    if (!request.borrowed && request.description != sched::invalid_description)
    {
        static_cast<void>(scheduler.release_description(request.description));
    }
    if (request.source != sched::invalid_description)
    {
        static_cast<void>(scheduler.release_description(request.source));
    }
    unpublish(request);
}

inline void settle_stop([[maybe_unused]] Kernel& kernel, [[maybe_unused]] sched::ProcessControlBlock& process)
{
#ifdef OK_PRIVATE_POLL_MASK
    auto& stop = stops[process.process_slot()];
    if (stop.load(std::memory_order_acquire))
    {
        const SignalHold signals;
        if (const auto signal = stop.load(std::memory_order_acquire))
        {
            private_jobctl_stop(kernel, process, signal);
        }
    }
#endif
}

inline bool work_due(sched::SchedulerState& scheduler, u64 now)
{
    // An expired sleeper needs a housekeeping pass before it can be picked.
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_FILE_IRQ_MODEL)
    // A masked line may still be at the controller, invisible to the router.
    if (interrupt::platform_irqs_started())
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
            auto ticket = scheduler.register_current_wait(
                sched::ThreadWaitReason::vfs_operation,
                request.sync.serial,
                sched::WaitClass::deferred
            );
            if (ticket)
            {
                request.ticket = ticket.value();
                if (!scheduler.arm_wait_deadline(request.ticket, now.value() + 1'000'000, sched::DeadlineAction::retry))
                {
                    static_cast<void>(scheduler.complete_wait(request.ticket, sched::WaitCompletion::ready));
                }
                else if (request.sync.ready)
                {
                    watch(scheduler, request);
                }
            }
        }
    }
    complete = false;
    return 0;
}

inline i64 run_sync(Kernel& kernel, Request& request, bool& complete)
{
    auto& scheduler = kernel.scheduler();
    const bool persistent = request.call.kind == Kind::sync_persistent;
    const auto status = [&]
    {
        auto& service = kernel.posix();
        auto* open = scheduler.open_description(request.description);
        const sched::PinnedDescription pin{scheduler, request.description, open, false};
        const posix::PosixService::FileBinding binding(service, request.fd, &pin);
        const fs::SyncScope scope(open->node, request.sync);
        return persistent ? service.sync_persistent(request.fd) : service.fsync(request.fd);
    }();
    if (request.sync.mount)
    {
        return park_sync(scheduler, request, complete);
    }
    const auto done = request.progress.done;
    release(scheduler, request);
    return done && status ? static_cast<i64>(done) : sync_result(status, persistent);
}

struct Slice
{
    sched::SchedulerState& scheduler;
    Request& request;
    linux_file_io::Progress& progress{request.progress};
    // A scalar transfer fitting one buffer never asks for another slice.
    Result<u64> start{
        request.call.size > sched::pipe_capacity || request.call.vectors.count || request.call.kind == Kind::copy
            ? arch::monotonic_nanoseconds()
            : Result<u64>{u64{0}}
    };
    bool yielded{};

    static std::optional<Result<usize>> try_page(
        const sched::OpenFileDescription& entry,
        const hw::AddressSpace& space,
        bool writing,
        uptr address,
        usize size,
        usize offset
    )
    {
        if (!entry.node || entry.native_shared_file || !size || size > hw::page_size - offset % hw::page_size
            || (writing ? !entry.writable : !entry.readable) || entry.pipe != sched::invalid_description
            || entry.pty_endpoint || entry.console || entry.input_console || !fs::mapped::provider
            || !fs::mapped::provider->transfer)
        {
            return {};
        }
        auto copy = [&](std::span<std::byte> bytes) { return uaccess::try_page_copy(space, address, bytes, writing); };
        fs::mapped::Transfer transfer{
            size,
            writing,
            &copy,
            [](void* context, std::span<std::byte> bytes) { return (*static_cast<decltype(copy)*>(context))(bytes); }
        };
        const auto result = [&]() -> Result<usize>
        {
            const fs::mapped::Hold hold;
            if (!entry.node->page_cache())
            {
                return transfer.decline();
            }
            return fs::mapped::provider->transfer(*entry.node, offset, transfer);
        }();
        if (transfer.retry && !result && result.status().code() == StatusCode::fault)
        {
            return {};
        }
        return fs::notify::transferred(entry, writing ? fs::notify::modify : fs::notify::access, result);
    }

    bool stop()
    {
        if (scheduler.exit_pending(request.caller.pid) || stop_signal(request).load(std::memory_order_acquire))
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
i64 advance(Kernel& kernel, sched::ProcessControlBlock& process, Request& request, bool& complete)
{
    auto& scheduler = kernel.scheduler();
    // Captured calls wait outside the FIFO and cannot hold up exec.
    if (!request.admitted && exec_drain[process.process_slot()])
    {
        const auto wait = scheduler.register_current_wait(
            sched::ThreadWaitReason::device_read,
            exec_channel(process),
            sched::WaitClass::deferred
        );
        if (!wait)
        {
            release(scheduler, request);
            return error(wait.status());
        }
        request.ticket = wait.value();
        complete = false;
        return 0;
    }
    request.admitted = true;
    const auto fd = request.fd;
    auto& pending = request.truncation;
    if (pending.create_from)
    {
        const auto& open = request.creation;
        const auto result =
            kernel.posix().openat_limited(fd, open.path.view(), open.flags, open.mode, open.maximum, &pending);
        if (!pending.slot)
        {
            release(scheduler, request);
            return result ? static_cast<i64>(result.value()) : error(result.status());
        }
        // A file created during the drain still needs the writer claim.
        request.target_truncation(scheduler, 0);
    }
    const auto& call = request.call;
    if (call.kind == Kind::fifo)
    {
        const auto* endpoint = scheduler.open_description(request.description);
        const auto reason =
            endpoint->readable ? sched::ThreadWaitReason::pipe_read : sched::ThreadWaitReason::pipe_write;
        const auto ticket = scheduler.register_current_wait(reason, endpoint->pipe);
        if (!ticket)
        {
            release(scheduler, request);
            return error(ticket.status());
        }
        const auto state = scheduler.pipe_readiness(endpoint->pipe);
        if (state
            && endpoint->fifo_peer_generation
                   == (endpoint->readable ? state.value().writer_generation : state.value().reader_generation))
        {
            request.ticket = ticket.value();
            request.stream_wait = reason;
            request.admitted = false;
            complete = false;
            return -11;
        }
        scheduler.cancel_current_wait(ticket.value());
        const auto result = kernel.posix().publish_truncate(pending);
        release(scheduler, request);
        return result ? static_cast<i64>(result.value()) : error(result.status());
    }
    auto& sync = request.sync;
    if (!request.borrowed)
    {
        if (const auto now = arch::monotonic_nanoseconds(); now)
        {
            sync.started = now.value();
            sync.yield = sync_slice;
        }
    }
    if (sync.mount)
    {
        const auto status = sync.poll();
        if (sync.mount)
        {
            return park_sync(scheduler, request, complete);
        }
        if (!status || (call.syncing() && !sync.retry))
        {
            // The data of a synchronous write is in the cache, but a failed
            // sync fails the call, like in run_sync.
            const auto done = request.progress.done;
            const auto result = done && (status || !call.syncing())
                                    ? static_cast<i64>(done)
                                    : sync_result(status, call.kind == Kind::sync_persistent);
            release(scheduler, request);
            return result;
        }
        if (!sync.retry && (call.kind == Kind::truncate || call.kind == Kind::ftruncate))
        {
            // The mount completed the shrink. Only descriptor publication remains.
            if (call.kind == Kind::ftruncate)
            {
                fs::notify::io(*scheduler.open_description(request.description), fs::notify::modify);
            }
            const auto result =
                call.kind == Kind::truncate ? kernel.posix().publish_truncate(pending) : Result<posix::Fd>{0};
            release(scheduler, request);
            return result ? static_cast<i64>(result.value()) : error(result.status());
        }
        if (sync.retry)
        {
            // The refused chunk moved nothing, and the transfer goes on there.
            // Staging it may have crossed vectors: find the range anew.
            request.progress.index = request.progress.start = 0;
            sync.retry = false;
            ++sync.joins;
        }
        else
        {
            publish_write(scheduler, request);
            const auto done = request.progress.done;
            // A staged scalar write can fault before filling its input buffer.
            const bool short_input = (call.kind == Kind::linux_positioned || call.kind == Kind::positioned)
                                     && !call.vectors.count && request.progress.short_input;
            if (sync.accepted < sync.length || done == call.size || short_input)
            {
                if (call.vector_flags & (linux_file_io::rwf_dsync | linux_file_io::rwf_sync))
                {
                    request.call.kind = Kind::sync;
                    return run_sync(kernel, request, complete);
                }
                release(scheduler, request);
                return static_cast<i64>(done);
            }
            sync.length = 0;
        }
    }
    if (std::exchange(request.counted, request.progress.done) != request.progress.done)
    {
        sync.joins = 0;
    }
    // Once a synchronous write has its data accepted, only its sync ends it:
    // neither success nor a second write would be true.
    const bool written = call.syncing() && request.progress.done;
    if (request.owns && !written && stop_signal(request).load(std::memory_order_acquire))
    {
        const auto done = request.progress.done;
        if (!done)
        {
            // Helping a checkpoint did not execute the captured call.
            drop_claims(scheduler, request);
            request.owns = request.admitted = false;
            if (call.kind == Kind::copy)
            {
                request.call.copy.started = false; // The positions are free to move.
            }
            complete = false;
            return 0;
        }
        release(scheduler, request);
        return static_cast<i64>(done);
    }
    if (const auto status = acquire(scheduler, request); !status)
    {
        release(scheduler, request);
        return error(status);
    }
    if (!request.owns)
    {
        complete = false;
        return 0;
    }
    if (call.syncing())
    {
        return run_sync(kernel, request, complete);
    }
    if (call.kind == Kind::truncate)
    {
        const auto result = [&]
        {
            auto* node = pending.slot ? scheduler.open_description(request.description)->node : pending.node;
            const fs::SyncScope scope(node, sync);
            return kernel.posix().finish_truncate(request.truncation, call.size);
        }();
        if (sync.mount)
        {
            return park_sync(scheduler, request, complete);
        }
        release(scheduler, request);
        return result ? static_cast<i64>(result.value()) : error(result.status());
    }
    auto* open = scheduler.open_description(request.description);
    if (call.kind == Kind::relative_lock)
    {
        i64 base{};
        {
            const sched::DescriptionPositionGuard position(scheduler.position_lock(open));
            base = static_cast<i64>(open->offset);
        }
        drop_claims(scheduler, request);
        // Keep the request published until the pin is released or transferred.
        i64 result;
        {
            auto pin = sched::PinnedDescription{scheduler, request.description, open, true};
            result = RecordLockCodec<Profile>::run(
                scheduler,
                kernel.posix(),
                process,
                pin,
                fd,
                call.size,
                complete,
                [&](std::span<u8> data)
                {
                    for (usize i = 0; i < data.size(); ++i)
                    {
                        data[i] = call.record[i];
                    }
                    return true;
                },
                [&](std::span<const u8> data)
                {
                    return uaccess::copy_to_user(
                        process.resources().native_space,
                        call.address,
                        data.data(),
                        data.size()
                    );
                },
                nullptr,
                base
            );
        }
        unpublish(request);
        return result;
    }
    linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, open};
    auto* const caller = scheduler.current_thread();
    // Only this thread arms a new generation. A wake can beat the return.
    const auto previous_generation = caller ? caller->wait_registration.ticket().generation : 0;
    Slice slice{scheduler, request};
    bool blocked{};
    const auto transfer = [&]() -> i64
    {
        const fs::SyncScope scope(open->node, sync);
        using Policy = posix::PositionedWritePolicy;
        switch (call.kind)
        {
            case Kind::linux_positioned:
            case Kind::sequential:
                if (call.vectors.count)
                {
                    return linux_file_io::vectored_rw(
                        access,
                        call.writing,
                        fd,
                        std::span<const PipeVector>{call.vectors.entries.data(), call.vectors.count},
                        blocked,
                        slice,
                        call.kind == Kind::linux_positioned ? std::optional<u64>{call.offset} : std::nullopt,
                        call.limit
                    );
                }
                if (call.kind == Kind::linux_positioned)
                {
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
                }
                return linux_file_io::regular_rw(access, call.writing, fd, call.address, call.size, blocked, slice);
            case Kind::positioned:
                return linux_file_io::positioned_rw<
                    Policy::native>(access, call.writing, fd, call.address, call.size, call.offset, call.limit, slice);
            case Kind::copy:
            {
                auto& source = *scheduler.open_description(request.source);
                const auto read = [&](std::span<std::byte> bytes, usize at)
                {
                    // The read may meet a checkpoint as well; it parks the same way.
                    const fs::SyncScope reading(source.node, sync);
                    return kernel.posix().pread(source, bytes, at);
                };
                const sched::PinnedDescription source_pin{scheduler, request.source, &source, false};
                return linux_file_io::copy_files(
                    kernel.posix(),
                    source_pin,
                    *open,
                    request.call.copy,
                    request.call.size,
                    call.limit,
                    read,
                    slice
                );
            }
            default:
                break;
        }
        const sched::PinnedDescription pin{scheduler, request.description, open, false};
        const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pin);
        if (call.kind == Kind::ftruncate)
        {
            const auto status = kernel.posix().ftruncate(fd, call.size);
            return status ? 0 : error(status);
        }
        if (call.kind == Kind::seek)
        {
            const auto result =
                kernel.posix().seek(fd, static_cast<i64>(call.offset), static_cast<posix::SeekWhence>(call.limit));
            return result ? static_cast<i64>(result.value()) : error(result.status());
        }
        return linux_file_io::linux_lseek<Profile>(access, call.kind == Kind::wide_seek, call.seek);
    };
    const i64 result = transfer();
    if (sync.mount)
    {
        return park_sync(scheduler, request, complete);
    }
    if (slice.yielded)
    {
        complete = false;
        return 0;
    }
    if (call.kind == Kind::copy && (call.copy.stream || call.copy.pipe_reader))
    {
        // Wait on the end that refused: an empty source pipe or a full target.
        auto* reader =
            call.copy.pipe_reader && !call.copy.target_full ? scheduler.open_description(request.source) : nullptr;
        if (result == -32)
        {
            queue_pipe_sigpipe(kernel, process, request.caller.tid);
        }
        if (result == -11 && !call.copy.nonblocking && !((reader ? reader : open)->flags & posix::o_NONBLOCK))
        {
            using Reason = sched::ThreadWaitReason;
            const auto arm = [&]() -> Result<sched::WaitTicket>
            {
                if (reader)
                {
                    return scheduler.arm_pipe_wait(Reason::pipe_read, reader->pipe);
                }
                if (open->native_tcp_handle)
                {
                    const net::ServiceScope scope;
                    auto key = kernel.native_tcp_waits().poll_channel(open->native_tcp_handle);
                    if (!key)
                    {
                        return Status::bad_descriptor("no TCP send channel");
                    }
                    auto ticket = scheduler.register_current_wait(Reason::tcp_stream, *key);
                    // TCP wait tickets do not link the poll channel automatically.
                    if (ticket && !scheduler.watch_channel(ticket.value(), Reason::tcp_stream, *key))
                    {
                        scheduler.cancel_current_wait(ticket.value());
                        return Status::no_memory("TCP copy wait channel");
                    }
                    auto ready = kernel.native_tcp().readiness(open->native_tcp_handle);
                    if (ticket && (!ready || ready.value().writable() || ready.value().terminal || ready.value().error))
                    {
                        static_cast<void>(scheduler.complete_wait(ticket.value(), sched::WaitCompletion::ready));
                    }
                    return ticket;
                }
                const auto pipe =
                    open->unix_write_pipe != sched::invalid_description ? open->unix_write_pipe : open->pipe;
                return scheduler.arm_pipe_wait(
                    Reason::pipe_write,
                    pipe,
                    open->unix_write_pipe == sched::invalid_description ? sched::pipe_capacity : 1
                );
            };
            const auto ticket = arm();
            if (!ticket)
            {
                release(scheduler, request);
                return error(ticket.status());
            }
            // A signal can restart only a zero-progress call. Release position
            // claims while parked, keeping both original descriptions pinned.
            drop_claims(scheduler, request);
            request.owns = request.admitted = false;
            request.call.copy.started = false;
            request.ticket = ticket.value();
            request.stream_wait = reader                    ? Reason::pipe_read
                                  : open->native_tcp_handle ? Reason::tcp_stream
                                                            : Reason::pipe_write;
            complete = false;
            return result;
        }
    }
    if (result > 0 && call.writing && open->node
        && (call.vector_flags & (linux_file_io::rwf_dsync | linux_file_io::rwf_sync)))
    {
        request.call.kind = Kind::sync;
        return run_sync(kernel, request, complete);
    }
    if (blocked && caller)
    {
        const auto wait = scheduler.wait_snapshot(process, *caller);
        if (wait.ticket.generation != previous_generation)
        {
            // Staging may have crossed vectors before the first byte was accepted.
            request.progress = {};
            drop_claims(scheduler, request);
            request.owns = false;
            request.admitted = false;
            request.ticket = wait.ticket;
            complete = false;
            return result;
        }
    }
    release(scheduler, request);
    return result;
}

template <lu::Profile Profile = lu::configured_native_profile()>
i64 run(Kernel& kernel, sched::ProcessControlBlock& process, Request& request, bool& complete)
{
    if (request.truncation.create_from || request.call.kind != Kind::copy)
    {
        return advance<Profile>(kernel, process, request, complete);
    }
    // The request is gone when the call completes.
    const auto copy = request.call.copy;
    const auto result = advance<Profile>(kernel, process, request, complete);
    return complete ? linux_file_io::store_offsets(process.resources().native_space, copy, result) : result;
}

template <lu::Profile Profile = lu::configured_native_profile()>
i64 begin(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& pin,
    i32 fd,
    const Call& call,
    bool& complete,
    const sched::PinnedDescription* source = nullptr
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
    // A single RAM write cannot park in the provider or yield between chunks.
    // Borrow the syscall pin, but join the same writer and stop protocol.
    if (!source && call.writing && !call.vectors.count && !call.vector_flags && call.size <= sched::pipe_capacity
        && (call.kind == Kind::sequential || call.kind == Kind::positioned || call.kind == Kind::linux_positioned)
        && pin->node && pin->node->ram_node() && static_cast<fs::RamNode*>(pin->node)->type() == fs::NodeType::regular
        && pin->pipe == sched::invalid_description && !pin->native_shared_file && !scheduler.shutdown_admission_closed()
        && !exec_drain[process.process_slot()])
    {
        {
            const Lock::Guard guard(lock);
            if (!owners && !stops[process.process_slot()].load(std::memory_order_relaxed))
            {
                publish(request, {process.pid(), thread->tid}, process.thread_index(*thread));
                request.admitted = request.owns = true;
                request.description = pin.id();
                request.position = call.kind == Kind::sequential;
                request.writer = sched::lock_file_key(pin.id(), *pin.get());
                owners = &request;
            }
        }
        if (request.owns)
        {
            linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, pin.get()};
            using Policy = posix::PositionedWritePolicy;
            bool blocked{};
            const auto result = call.kind == Kind::sequential
                                    ? linux_file_io::regular_rw(access, true, fd, call.address, call.size, blocked)
                                : call.kind == Kind::linux_positioned
                                    ? linux_file_io::positioned_rw<Policy::linux_append>(
                                          access,
                                          true,
                                          fd,
                                          call.address,
                                          call.size,
                                          call.offset,
                                          call.limit
                                      )
                                    : linux_file_io::positioned_rw<Policy::native>(
                                          access,
                                          true,
                                          fd,
                                          call.address,
                                          call.size,
                                          call.offset,
                                          call.limit
                                      );
            drop_claims(scheduler, request);
            request.caller = {};
            request.admitted = request.owns = request.position = false;
            request.description = sched::invalid_description;
            request.writer = 0;
            active[request.index].store(0, std::memory_order_release);
            return result;
        }
    }
    // A scalar pread cannot yield for a second chunk. The syscall pin
    // covers this turn, including promotion if admission or a sync parks.
    const bool borrow = !source && !call.writing && !call.vectors.count && call.size <= sched::pipe_capacity
                        && (call.kind == Kind::positioned || call.kind == Kind::linux_positioned)
                        && !scheduler.shutdown_admission_closed();
    if (borrow && !exec_drain[process.process_slot()])
    {
        // Pair with prepare_stop. A read has no FIFO claim and only a
        // checkpoint can require a continuation for a single chunk.
        auto& count = readers[process.process_slot()];
        count.fetch_add(1, std::memory_order_seq_cst);
        if (!stops[process.process_slot()].load(std::memory_order_seq_cst))
        {
            publish(request, {process.pid(), thread->tid}, process.thread_index(*thread));
            linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, pin.get()};
            const auto result = [&]
            {
                const fs::SyncScope scope(pin->node, request.sync);
                Slice slice{scheduler, request};
                return linux_file_io::positioned_rw<posix::PositionedWritePolicy::native>(
                    access,
                    false,
                    fd,
                    call.address,
                    call.size,
                    call.offset,
                    call.limit,
                    slice
                );
            }();
            request.progress = {};
            if (!request.sync.mount)
            {
                request.caller = {};
                active[request.index].store(0, std::memory_order_release);
                count.fetch_sub(1, std::memory_order_release);
                return result;
            }
            if (auto status = scheduler.retain_description(pin.id()); !status)
            {
                unpublish(request);
                count.fetch_sub(1, std::memory_order_release);
                return error(status);
            }
            request.description = pin.id();
            request.fd = fd;
            request.call = call;
            count.fetch_sub(1, std::memory_order_release);
            return park_sync(scheduler, request, complete);
        }
        count.fetch_sub(1, std::memory_order_release);
    }
    if (!borrow)
    {
        if (auto status = scheduler.retain_description(pin.id()); !status)
        {
            return error(status);
        }
    }
    OK_PATH_COUNT(file_requests);
    request.borrowed = borrow;
    if (source)
    {
        if (auto status = scheduler.retain_description(source->id()); !status)
        {
            static_cast<void>(scheduler.release_description(pin.id()));
            return error(status);
        }
    }
    publish(request, {process.pid(), thread->tid}, process.thread_index(*thread));
    request.description = pin.id();
    request.source = source ? source->id() : sched::invalid_description;
    request.source_position = source && !call.copy.source_placed && !call.copy.pipe_reader;
    request.fd = fd;
    request.call = call;
    if (call.vector_flags)
    {
        linux_file_io::VectorRequest{.flags = call.vector_flags, .writing = call.writing}.configure(request.progress);
    }
    // Sync defers a stop while it can be the only finisher, without excluding transfers.
    request.position = !call.syncing() && call.kind != Kind::positioned && call.kind != Kind::linux_positioned
                       && call.kind != Kind::ftruncate && !(source && (call.copy.target_placed || call.copy.stream));
    request.writer = call.writing && !call.copy.stream ? sched::lock_file_key(pin.id(), *pin.get()) : 0;
    const auto result = run<Profile>(kernel, process, request, complete);
    if (borrow && request.caller.tid)
    {
        if (auto status = scheduler.retain_description(pin.id()); !status)
        {
            if (request.ticket.thread)
            {
                unwatch(request);
                scheduler.cancel_current_wait(request.ticket);
                request.ticket = {};
            }
            release(scheduler, request);
            complete = true;
            return error(status);
        }
        request.borrowed = false;
    }
    return result;
}

inline i64 sync(Kernel& kernel, sched::ProcessControlBlock& process, i32 fd, bool persistent, bool& complete)
{
    auto& service = kernel.posix();
    const auto pin = service.pin(fd);
    if (!pin || !pin->node || pin->node->ram_node())
    {
        const posix::PosixService::FileBinding binding(service, fd, &pin);
        return sync_result(persistent ? service.sync_persistent(fd) : service.fsync(fd), persistent);
    }
    return begin(kernel, process, pin, fd, {.kind = persistent ? Kind::sync_persistent : Kind::sync}, complete);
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

struct FileCalls
{
    static i64 vectors(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        const sched::PinnedDescription& pin,
        i32 fd,
        const linux_file_io::VectorRequest& vector,
        bool& complete
    )
    {
        return begin(
            kernel,
            process,
            pin,
            fd,
            {.kind = vector.position ? Kind::linux_positioned : Kind::sequential,
             .writing = vector.writing,
             .size = vector.size,
             .offset = vector.position.value_or(0),
             .limit = vector.limit,
             .vectors = vector.vectors,
             .vector_flags = vector.flags},
            complete
        );
    }

    static i64 copy(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        const sched::PinnedDescription& source,
        const sched::PinnedDescription& target,
        const linux_file_io::FileCopy& copy,
        usize size,
        u64 limit,
        bool& complete
    )
    {
        return begin(
            kernel,
            process,
            target,
            -1,
            {.kind = Kind::copy, .writing = true, .size = size, .limit = limit, .copy = copy},
            complete,
            &source
        );
    }

    static i64 ftruncate(Kernel& kernel, sched::ProcessControlBlock& process, i32 fd, usize size, bool& complete)
    {
        const auto pin = kernel.posix().pin(fd);
        if (!pin || !pin->writable)
        {
            return -9;
        }
        return begin(kernel, process, pin, fd, {.kind = Kind::ftruncate, .writing = true, .size = size}, complete);
    }

    template <class Prepare>
    static i64 prepare(Kernel& kernel, sched::ProcessControlBlock& process, usize size, bool& complete, Prepare invoke)
    {
        auto& scheduler = kernel.scheduler();
        auto* thread = scheduler.current_thread();
        if (!thread || thread->owner != process.pid())
        {
            return -9;
        }
        auto& request = requests[process.thread_index(*thread)];
        if (request.caller.tid)
        {
            return -16;
        }
        auto& pending = request.truncation;
        const auto result = invoke(request);
        if (!pending.node && !pending.slot && !pending.create_from)
        {
            return result;
        }
        publish(request, {process.pid(), thread->tid}, process.thread_index(*thread));
        if (!pending.create_from)
        {
            request.target_truncation(scheduler, size);
        }
        return run(kernel, process, request, complete);
    }

    static i64 truncate(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        std::string_view path,
        usize size,
        bool& complete
    )
    {
        return prepare(
            kernel,
            process,
            size,
            complete,
            [&](Request& request)
            {
                const auto status = kernel.posix().truncate(path, size, &request.truncation);
                return status ? 0 : error(status);
            }
        );
    }

    static i64 open(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        i32 dirfd,
        std::string_view path,
        u32 flags,
        u32 mode,
        u64 maximum,
        bool& complete
    )
    {
        return prepare(
            kernel,
            process,
            0,
            complete,
            [&](Request& request)
            {
                auto& pending = request.truncation;
                pending.defer_create = exec_drain[process.process_slot()];
                PathString saved;
                if (pending.defer_create)
                {
                    if (auto status = saved.assign_parked(path); !status)
                    {
                        return error(status);
                    }
                }
                const auto result = kernel.posix().openat_limited(dirfd, path, flags, mode, maximum, &pending);
                if (pending.create_from)
                {
                    request.fd = dirfd;
                    ::new (&request.creation) Creation{saved.take(), flags, mode, maximum};
                    request.creating = true;
                }
                return result ? static_cast<i64>(result.value()) : error(result.status());
            }
        );
    }

    template <lu::Profile Profile>
    static i64 relative(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        const sched::PinnedDescription& pin,
        i32 fd,
        u32 command,
        uptr address,
        const std::array<u8, 36>& data,
        bool& complete
    )
    {
        return begin<Profile>(
            kernel,
            process,
            pin,
            fd,
            {.kind = Kind::relative_lock, .address = address, .size = command, .record = data},
            complete
        );
    }
};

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
            && kernel.scheduler().observe_wait(
                   process,
                   thread,
                   request.ticket,
                   request.stream_wait != sched::ThreadWaitReason::none ? request.stream_wait
                   : request.sync.mount                                 ? sched::ThreadWaitReason::vfs_operation
                                                                        : sched::ThreadWaitReason::device_read
               ) != sched::WaitCompletion::ready))
    {
        release(kernel.scheduler(), request);
        return -125;
    }
    unwatch(request);
    request.ticket = {};
    request.stream_wait = sched::ThreadWaitReason::none;
#ifdef OK_PRIVATE_POLL_MASK
    private_condemn_pending(kernel, process, thread);
#endif
    if (kernel.scheduler().exit_pending(process.pid()))
    {
        const auto done = request.progress.done;
        release(kernel.scheduler(), request);
        return done ? static_cast<i64>(done) : -4;
    }
    return run(kernel, process, request, complete);
}
} // namespace file_io
} // namespace ok::user::native::runtime_detail

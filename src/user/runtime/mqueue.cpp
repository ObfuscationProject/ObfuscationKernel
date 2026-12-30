#include "../../ipc/mqueue.hpp"

#include "mqueue_abi.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace queues
{
namespace mq = sched::mqueue;
using Op = lu::Operation;
constexpr auto profile = lu::configured_native_profile();
using Codec = lu::QueueCodec<profile>;
using Flags = Codec::Flags;
using Args = std::array<u64, 6>;
using Process = sched::ProcessControlBlock;

u64 available(Process& process)
{
    auto& resources = process.resources();
    const sched::FilesLock::Lock::Guard hold(resources.files_lock.lock());
    return resources.limits.linux_limit(mq::resource).current;
}

u64 staging(u32 uid);

i64 name_call(Kernel& kernel, Process& process, Op op, const Args& a)
{
    auto& resources = process.resources();
    auto& space = resources.native_space;
    FixedString<256> name;
    if (auto status = uaccess::copy_string(space, a[0], name); !status)
    {
        return status.code() == StatusCode::overflow ? -36 : -14;
    }
    if (!name.size())
    {
        return -2;
    }
    if (name.view().find('/') != std::string_view::npos)
    {
        return -13;
    }
    if (name.view() == "." || name.view() == "..")
    {
        return -13;
    }
    const auto& credentials = process.credentials();
    if (op == Op::mq_unlink)
    {
        return mq::unlink(&kernel.scheduler(), name.view(), credentials.euid);
    }
    const u32 flags = a[1], access = flags & 3;
    if (access == 3
        || flags & ~(3 | Flags::create | Flags::exclusive | Flags::nonblock | Flags::cloexec | Flags::largefile))
    {
        return -22;
    }
    lu::QueueAttributes attr{0, mq::msg_default, mq::msgsize_default};
    if ((flags & Flags::create) && a[3])
    {
        Codec::Record record{};
        if (!uaccess::copy_from_user(space, record.data(), a[3], record.size()))
        {
            return -14;
        }
        attr = Codec::decode(record);
    }
    auto& scheduler = kernel.scheduler();
    if (mq::refuse_allocation())
    {
        return -12;
    }
    auto slot = scheduler.reserve_descriptor_slot(resources);
    if (!slot)
    {
        return error(slot.status());
    }
    const auto fd = slot.value().fd;
    sched::DesktopHandle handle{};
    bool created{};
    u32 mask;
    u64 limit;
    {
        const sched::FilesLock::Lock::Guard hold(resources.files_lock.lock());
        mask = resources.file_mode_mask;
        limit = resources.limits.linux_limit(mq::resource).current;
    }
    const auto held = staging(credentials.uid);
    auto result = mq::open(
        &scheduler,
        scheduler.file_pages(),
        credentials,
        process.groups(),
        name,
        access,
        flags & Flags::create,
        flags & Flags::exclusive,
        a[2] & 0777 & ~mask,
        attr.maximum,
        attr.size,
        limit > held ? limit - held : 0,
        handle,
        created
    );
    if (!result)
    {
        auto id = mq::refuse_allocation()
                      ? Result<u16>(Status::no_memory())
                      : scheduler.allocate_description(
                            sched::OpenFileDescription{
                                .used = true,
                                .readable = access != posix::o_WRONLY,
                                .writable = access != posix::o_RDONLY,
                                .flags = access | ((flags & Flags::nonblock) ? posix::o_NONBLOCK : 0U),
                                .desktop = handle
                            }
                        );
        if (id)
        {
            auto status = mq::refuse_allocation()
                              ? Status::no_memory()
                              : scheduler.install_reserved_descriptor(resources, slot.value(), id.value(), true);
            if (status)
            {
                return fd;
            }
            scheduler.discard_description(id.value());
            result = error(status);
        }
        else
        {
            result = error(id.status());
        }
        mq::close(handle, created);
    }
    scheduler.cancel_descriptor_slot(resources, slot.value());
    return result;
}

i64 attributes(const hw::AddressSpace& space, sched::OpenFileDescription& file, const mq::Queue& q, const Args& a)
{
    Codec::Record bytes{};
    u32 flags{};
    if (a[1])
    {
        if (!uaccess::copy_from_user(space, bytes.data(), a[1], bytes.size()))
        {
            return -14;
        }
        auto next = Codec::decode(bytes).flags;
        if (next != 0 && next != Flags::nonblock)
        {
            return -22;
        }
        flags = next ? posix::o_NONBLOCK : 0;
    }
    if (a[2])
    {
        bytes = Codec::encode({(file.flags & posix::o_NONBLOCK) ? Flags::nonblock : 0U, q.maximum, q.size, q.count});
        if (!uaccess::copy_to_user(space, a[2], bytes.data(), bytes.size()))
        {
            return -14;
        }
    }
    if (a[1])
    {
        file.flags.update(posix::o_NONBLOCK, flags);
    }
    return 0;
}

// The signal gate serializes transfers and cancellations. The table lock
// publishes metadata to descriptor operations, never across user access.
struct Wait
{
    mq::Queue* queue{};
    sched::WaitTicket ticket{};
    u16 description{};
    u32 uid{};
    bool sending{}, timed{};
    uptr buffer{}, priority{};
    usize length{};
    u64 until{}, sequence{};
    mq::Storage<mq::msgsize_max> payload{};
};

constinit std::array<Wait, mq::waiters_max> waits{};
constinit u64 sequence{};

u64 staging(u32 uid)
{
    u64 held{};
    for (const auto& w : waits)
    {
        if (w.queue && w.sending && w.uid == uid)
        {
            held += mq::pages_for(w.length) * sizeof(mq::Page);
        }
    }
    return held;
}

Wait* first(mq::Queue& q, bool sending)
{
    Wait* head{};
    for (auto& w : waits)
    {
        if (w.queue == &q && w.sending == sending && (!head || head->sequence > w.sequence))
        {
            head = &w;
        }
    }
    return head;
}

void wake(sched::SchedulerState& scheduler, mq::Queue& q)
{
    for (bool sending : {false, true})
    {
        if (sending ? q.count < q.maximum : q.count != 0)
        {
            if (auto* w = first(q, sending))
            {
                static_cast<void>(scheduler.complete_wait(w->ticket, sched::WaitCompletion::ready));
            }
        }
    }
}

void retire(sched::SchedulerState& scheduler, Wait& w)
{
    auto& q = *w.queue;
    const sched::PinnedDescription pin(scheduler, w.description, scheduler.open_description(w.description), true);
    {
        const mq::Lock::Guard hold(mq::lock);
        w.payload.clear(q.pool);
    }
    w = {};
    wake(scheduler, q);
}

i64 deadline(Wait& w, u64& at)
{
    if (!w.timed)
    {
        return 0;
    }
    auto sample = arch::realtime_sample();
    if (!sample)
    {
        return error(sample.status());
    }
    const auto [seconds, nanos] = sample.value().value;
    constexpr u64 second = 1000000000;
    const auto wall = seconds < 0                                     ? 0
                      : static_cast<u64>(seconds) >= ~u64{0} / second ? ~u64{0}
                                                                      : seconds * second + nanos;
    if (wall >= w.until)
    {
        return -110;
    }
    const auto mono = sample.value().monotonic.nanoseconds;
    const auto remaining = w.until - wall;
    at = remaining > ~u64{0} - mono ? ~u64{0} : mono + remaining;
    return 0;
}

i64 park(sched::SchedulerState& scheduler, Wait& w, u64 at, bool& complete)
{
    if (mq::refuse_allocation())
    {
        return -12;
    }
    auto ticket = scheduler.register_current_wait(
        sched::ThreadWaitReason::device_read,
        w.timed ? sched::mqueue_timed_key : sched::mqueue_block_key
    );
    if (!ticket)
    {
        return error(ticket.status());
    }
    w.ticket = ticket.value();
    if (w.timed && !scheduler.arm_wait_deadline(w.ticket, at, sched::DeadlineAction::retry))
    {
        scheduler.cancel_current_wait(w.ticket);
        return -12;
    }
    complete = false;
    return -11;
}

i64 notify(
    sched::SchedulerState& scheduler,
    Process& process,
    const sched::PinnedDescription& pin,
    mq::Queue& q,
    const Args& a
)
{
    auto& resources = process.resources();
    lu::SignalEvent event{};
    std::optional<sched::PinnedDescription> socket;
    std::array<u8, mq::Cookie::size> cookie{};
    if (a[1])
    {
        std::array<u8, Codec::sigevent_bytes> bytes{};
        if (!uaccess::copy_from_user(resources.native_space, bytes.data(), a[1], bytes.size()))
        {
            return -14;
        }
        event = Codec::decode_sigevent(bytes);
        if (event.notify == lu::sigev_thread)
        {
            if (!uaccess::copy_from_user(resources.native_space, cookie.data(), event.value, cookie.size()))
            {
                return -14;
            }
            socket.emplace(scheduler.pin_descriptor(resources, event.signal, true));
            if (!*socket || !(*socket)->route.socket)
            {
                return -9;
            }
        }
        else if (event.notify != lu::sigev_none && event.notify != lu::sigev_signal)
        {
            return -22;
        }
        if (event.notify == lu::sigev_signal)
        {
#ifdef OK_PRIVATE_POLL_MASK
            if (event.signal < 0 || static_cast<u32>(event.signal) > SignalActionCodec<profile>::max_signal)
            {
                return -22;
            }
#else
            return -95;
#endif
        }
    }
    mq::Cookie cancelled{};
    {
        const sched::FilesLock::Lock::Guard files(resources.files_lock.lock());
        const auto* slot = resources.files.entry(static_cast<i32>(a[0]));
        if (!slot || !slot->used || slot->open != pin.get())
        {
            return -9;
        }
        const mq::Lock::Guard hold(mq::lock);
        if (!a[1])
        {
            if (q.registration.owner == &resources)
            {
                cancelled = std::exchange(q.registration, {}).cookie;
            }
        }
        else
        {
            if (q.registration.owner)
            {
                return -16;
            }
            mq::Cookie channel{};
            if (socket)
            {
                auto* packet = sched::acquire_file_page<sched::RouteDump::Packet>(q.pool);
                if (!packet)
                {
                    return -12;
                }
                __builtin_memcpy(packet->bytes.data(), cookie.data(), cookie.size());
                channel = {packet, socket->take_reference()};
            }
            q.registration = {
                &resources,
                process.pid(),
                event.value,
                static_cast<u32>(event.notify),
                event.notify == lu::sigev_signal ? static_cast<u32>(event.signal) : 0U,
                channel
            };
        }
    }
    mq::deliver(scheduler, cancelled, false);
    return 0;
}

// Keep the registration and the empty queue intact if signal admission fails.
// The signal gate prevents delivery until the message has been committed.
i64 publish(Kernel& kernel, Process& process, mq::Queue& q, mq::Message message)
{
    mq::Queue::Registration event{};
    {
        const mq::Lock::Guard hold(mq::lock);
        if (!q.count && !first(q, false))
        {
            event = q.registration;
        }
        if (!event.signal)
        {
            if (event.owner)
            {
                q.registration = {};
            }
            q.push(message);
        }
    }
    if (!event.signal)
    {
        mq::deliver(kernel.scheduler(), event.cookie, true);
        return 0;
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (event.signal)
    {
        if (auto* recipient = kernel.scheduler().find(event.subscriber);
            recipient && &recipient->resources() == event.owner)
        {
            constexpr auto code = sched::PendingSignalInfo::message_code(SignalActionCodec<profile>::max_signal);
            const sched::PendingSignalInfo info{
                .signal = event.signal,
                .code = code,
                .sender_pid = static_cast<u32>(process.pid()),
                .sender_uid = process.credentials().uid,
                .value = event.value
            };
            auto outcome =
                private_generate_signal(kernel, *recipient, {.info = info, .kernel = true, .broadcast = true});
            if (auto result = private_job_signal_result(outcome))
            {
                return result;
            }
        }
    }
#else
    static_cast<void>(kernel);
    static_cast<void>(process);
#endif
    const mq::Lock::Guard hold(mq::lock);
    if (event.owner)
    {
        q.registration = {};
    }
    q.push(message);
    return 0;
}

i64 move(Kernel& kernel, Process& process, Wait& w)
{
    auto& q = *w.queue;
    const auto& space = process.resources().native_space;
    const auto message = q.order[w.sending ? q.count : 0];
    const auto start = message.slot * q.size;
    if (w.sending)
    {
        if (!q.storage.transfer(
                start,
                w.length,
                [&](u8* data, usize done, usize part)
                {
                    if (!w.sequence)
                    {
                        return uaccess::copy_from_user(space, data, w.buffer + done, part).ok();
                    }
                    return w.payload.transfer(
                        done,
                        part,
                        [&](const u8* saved, usize offset, usize count)
                        {
                            __builtin_memcpy(data + offset, saved, count);
                            return true;
                        }
                    );
                }
            ))
        {
            return -14;
        }
        if (auto result =
                publish(kernel, process, q, {static_cast<u32>(w.priority), static_cast<u16>(w.length), message.slot}))
        {
            return result;
        }
    }
    else
    {
        auto priority = Codec::priority(message.priority);
        if (w.priority && !uaccess::copy_to_user(space, w.priority, priority.data(), priority.size()))
        {
            return -14;
        }
        if (!uaccess::user_bounds(w.buffer, message.length))
        {
            return -14;
        }
        if (!q.storage.transfer(
                start,
                message.length,
                [&](const u8* data, usize done, usize part)
                { return uaccess::copy_to_user(space, w.buffer + done, data, part).ok(); }
            ))
        {
            return -14;
        }
        const mq::Lock::Guard hold(mq::lock);
        q.pop();
    }
    kernel.scheduler().wake_waiters(sched::ThreadWaitReason::device_read, sched::mqueue_wait_key(q.handle, !w.sending));
    wake(kernel.scheduler(), q);
    return w.sending ? 0 : message.length;
}

i64 transfer(
    Kernel& kernel,
    Process& process,
    sched::PinnedDescription& pin,
    mq::Queue& q,
    Op op,
    const Args& a,
    bool& complete
)
{
    const bool sending = op == Op::mq_timedsend || op == Op::mq_timedsend_time64;
    Wait request{
        .queue = &q,
        .sending = sending,
        .timed = a[4] != 0,
        .buffer = static_cast<uptr>(a[1]),
        .priority = static_cast<uptr>(sending ? static_cast<u32>(a[3]) : a[3]),
        .length = static_cast<usize>(a[2])
    };
    auto& space = process.resources().native_space;
    if (request.timed)
    {
        const auto format = Codec::format(op);
        std::array<u8, 16> bytes{};
        const auto size = Codec::Abi::timespec_size(format);
        if (!uaccess::copy_from_user(space, bytes.data(), a[4], size))
        {
            return -14;
        }
        auto pair = Codec::Abi::decode_timespec({bytes.data(), size}, format);
        if (!pair || pair.value().seconds < 0)
        {
            return -22;
        }
        constexpr u64 horizon = 0x7fffffffffffffffULL;
        const auto seconds = static_cast<u64>(pair.value().seconds);
        request.until = seconds >= horizon / 1000000000 ? horizon : seconds * 1000000000 + pair.value().nanoseconds;
    }
    if (sending && request.priority >= mq::priority_limit)
    {
        return -22;
    }
    if (sending ? !pin->writable : !pin->readable)
    {
        return -9;
    }
    if (sending ? request.length > q.size : request.length < q.size)
    {
        return -90;
    }
    if (sending && !uaccess::user_bounds(request.buffer, request.length))
    {
        return -14;
    }
    if ((sending ? q.count < q.maximum : q.count != 0) && !first(q, sending))
    {
        return move(kernel, process, request);
    }
    if (pin->flags & posix::o_NONBLOCK)
    {
        return -11;
    }
    u64 at{};
    if (auto result = deadline(request, at))
    {
        return result;
    }
    if (sequence == ~u64{0})
    {
        return -75;
    }
    for (auto& w : waits)
    {
        if (w.queue)
        {
            continue;
        }
        if (sending && request.length)
        {
            request.uid = process.credentials().uid;
            const auto limit = available(process);
            {
                const mq::Lock::Guard hold(mq::lock);
                if (mq::reserved(request.uid) + staging(request.uid) + mq::pages_for(request.length) * sizeof(mq::Page)
                    > limit)
                {
                    return -12;
                }
                if (!request.payload.reserve(q.pool, request.length))
                {
                    return -12;
                }
            }
            if (!request.payload.transfer(
                    0,
                    request.length,
                    [&](u8* data, usize done, usize part)
                    { return uaccess::copy_from_user(space, data, request.buffer + done, part).ok(); }
                ))
            {
                const mq::Lock::Guard hold(mq::lock);
                request.payload.clear(q.pool);
                return -14;
            }
        }
        auto result = park(kernel.scheduler(), request, at, complete);
        if (complete)
        {
            const mq::Lock::Guard hold(mq::lock);
            request.payload.clear(q.pool);
            return result;
        }
        request.sequence = ++sequence;
        request.description = pin.take_reference();
        w = request;
        return result;
    }
    return -12;
}
} // namespace queues

void cancel_queue_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    const SignalHold hold;
    for (auto& w : queues::waits)
    {
        if (w.queue && w.ticket.owner == pid && (!tid || tid == w.ticket.thread))
        {
            static_cast<void>(kernel.scheduler().complete_wait(w.ticket, sched::WaitCompletion::cancelled));
            queues::retire(kernel.scheduler(), w);
        }
    }
}

i64 queue_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    lu::Operation op,
    bool& complete
)
{
    const SignalHold hold;
    auto& scheduler = kernel.scheduler();
    for (auto& w : queues::waits)
    {
        if (!w.queue || w.ticket.owner != process.pid() || w.ticket.thread != thread.tid)
        {
            continue;
        }
        auto& q = *w.queue;
        i64 result = -4;
        if (w.ticket == thread.wait_registration.ticket()
            && thread.wait_registration.completion() == sched::WaitCompletion::ready)
        {
            u64 at{};
            result = queues::deadline(w, at);
            if (!result)
            {
                if (queues::first(q, w.sending) == &w && (w.sending ? q.count < q.maximum : q.count != 0))
                {
                    result = queues::move(kernel, process, w);
                }
                else
                {
                    result = queues::park(scheduler, w, at, complete);
                }
            }
        }
        if (complete)
        {
            queues::retire(scheduler, w);
        }
        return result;
    }
    auto& resources = process.resources();
    auto decoded = lu::ConfiguredNativeBridge::decode_call_copying_stack(
        thread.native_frame,
        lu::queue_arguments(op),
        [&](uptr address, std::span<u8> bytes)
        { return uaccess::copy_from_user(resources.native_space, bytes.data(), address, bytes.size()); }
    );
    if (!decoded)
    {
        return -14;
    }
    const auto& a = decoded.value().arguments;
    if (op == lu::Operation::mq_open || op == lu::Operation::mq_unlink)
    {
        return queues::name_call(kernel, process, op, a);
    }
    auto pin = scheduler.pin_descriptor(resources, static_cast<i32>(a[0]), true);
    if (!pin || pin->desktop.kind != sched::DesktopKind::mqueue)
    {
        return -9;
    }
    auto* q = sched::mqueue::find(pin->desktop);
    if (!q)
    {
        return -9;
    }
    if (op == lu::Operation::mq_getsetattr)
    {
        return queues::attributes(resources.native_space, *pin.get(), *q, a);
    }
    if (op == lu::Operation::mq_notify)
    {
        return queues::notify(scheduler, process, pin, *q, a);
    }
    return queues::transfer(kernel, process, pin, *q, op, a, complete);
}
} // namespace runtime_detail
} // namespace ok::user::native

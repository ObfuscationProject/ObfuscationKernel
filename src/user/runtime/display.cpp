// Display, input and seat descriptors (docs/modules/display-input.md): ioctl,
// read and mmap on /dev/displayN, /dev/input/eventN and /dev/seat0 for native
// programs, dumb buffer storage and the seat0 retirement of an exiting process.
#include "../../interrupt/seat_wake.hpp"
#include "ok/display/seat.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/sched/owed_wakes.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/user/native_sleep.hpp"
#include "private.hpp"

#include <atomic>

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
using display::BufferStorage;

// An input read copies through a stack chunk of this many events (1 KiB)
// rather than a stack array as deep as the seat0 queue.
constexpr usize input_read_chunk = 64;
static_assert(display::input_queue_capacity % input_read_chunk == 0);

// Dumb buffers are sealed shared-memory files of the native page pool, which
// draws from the kernel frame allocator: mapped with the memfd mapping path,
// retired by the file table once the last alias is unmapped.
BufferStorage encode(SharedFileHandle handle)
{
    return {{handle.owner, handle.generation, handle.slot}};
}

SharedFileHandle decode(const BufferStorage& storage)
{
    return {storage.words[0], storage.words[1], static_cast<u16>(storage.words[2])};
}

Result<BufferStorage> allocate_storage(usize length, u32 uid, u32 gid)
{
    if (!shared_files.ready())
    {
        return Status::not_initialized("dumb buffers need the native page pool");
    }
    auto reservation = shared_files.reserve("display-buffer", uid, gid);
    if (!reservation)
    {
        return reservation.status();
    }
    auto published = reservation.value().publish();
    if (!published)
    {
        return published.status();
    }
    const auto handle = published.value();
    auto status = shared_files.initialize_size(handle, length);
    if (status)
    {
        status = shared_files.add_seals(
            handle,
            SharedMemoryFiles::seal_shrink | SharedMemoryFiles::seal_grow | SharedMemoryFiles::seal_seal
        );
    }
    if (!status)
    {
        static_cast<void>(shared_files.release_description(handle));
        return status;
    }
    return encode(handle);
}

Status release_storage(const BufferStorage& storage)
{
    return shared_files.release_description(decode(storage));
}

const std::byte* storage_page(const BufferStorage& storage, usize index)
{
    auto frame = shared_files.page(decode(storage), index);
    return frame ? reinterpret_cast<const std::byte*>(frame.value().address) : nullptr;
}

bool alive(Kernel& kernel, display::SeatPid pid)
{
    const auto* process = kernel.scheduler().find(pid);
    return process && !process->departed();
}

struct Target
{
    fs::DisplayNode node{};
    sched::PinnedDescription description{};
};

Target target_of(Kernel& kernel, uptr fd)
{
    if (static_cast<__INTPTR_TYPE__>(fd) < 0 || fd >= sched::max_process_fds)
    {
        return {};
    }
    auto description = kernel.posix().pin(static_cast<i32>(fd));
    if (!description || !description->used || !description->node)
    {
        return {};
    }
    return {description->node->display_node(), std::move(description)};
}

template <typename T>
bool load(const hw::AddressSpace& space, uptr address, T& value)
{
    return static_cast<bool>(uaccess::copy_from_user(space, &value, address, sizeof(value)));
}

template <typename T>
bool store_display(const hw::AddressSpace& space, uptr address, const T& value)
{
    return static_cast<bool>(uaccess::copy_to_user(space, address, &value, sizeof(value)));
}

constinit std::atomic<bool> service_due{};

void publish_seat_inputs(bool active)
{
    const interrupt::SeatPostLock::Guard guard(interrupt::seat_post_lock);
    if (!active)
    {
        interrupt::seat_work_pending.store(0, std::memory_order_release);
    }
    for (u32 index = 0; index < display::max_inputs; ++index)
    {
        const auto* device = active ? display::seat().input_device(index) : nullptr;
        interrupt::seat_inputs[index] = device;
    }
}

i64 seat_control(Kernel& kernel, sched::ProcessControlBlock& process, uptr request, uptr argument)
{
    auto& space = process.resources().native_space;
    auto& seat = display::seat();
    if (request == OK_SEAT_IOC_RELEASE)
    {
        const auto status = seat.release(process.pid());
        display::reclaim_rescue_console();
        return error(status);
    }
    if (request != OK_SEAT_IOC_ACQUIRE)
    {
        return -OK_ENOTTY;
    }
    ok_seat_lease lease{};
    if (!load(space, argument, lease))
    {
        return -OK_EFAULT;
    }
    if (lease.size != sizeof(lease) || lease.version != OK_SEAT_UAPI_VERSION || lease.seat || lease.flags)
    {
        return -OK_EINVAL;
    }
    const bool held = seat.holds(process.pid());
    // Arm before the first poll can bind the input line.
    publish_seat_inputs(true);
    auto generation = seat.acquire(process.pid(), [&](display::SeatPid pid) { return alive(kernel, pid); });
    display::reclaim_rescue_console(); // A dead holder's displays, if any.
    if (!generation)
    {
        return error(generation.status());
    }
    lease.generation = generation.value();
    if (!store_display(space, argument, lease))
    {
        // A lease from an earlier call survives a bad pointer in this one.
        if (!held)
        {
            static_cast<void>(seat.release(process.pid()));
        }
        return -OK_EFAULT;
    }
    if (!held)
    {
        // Event-only presents rely on the service pass for poll readiness.
        service_due.store(true, std::memory_order_release);
        smp::return_work[0].post();
    }
    return 0;
}

i64 display_control(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    u32 display,
    uptr request,
    uptr argument,
    bool& complete
)
{
    auto& space = process.resources().native_space;
    auto& seat = display::seat();
    const auto pid = process.pid();
    switch (request)
    {
        case OK_DISPLAY_IOC_GET_INFO:
        {
            auto info = seat.display_info(display);
            if (!info)
            {
                return error(info.status());
            }
            u32 size{};
            if (!load(space, argument, size))
            {
                return -OK_EFAULT;
            }
            if (size != sizeof(ok_display_info))
            {
                return -OK_EINVAL;
            }
            return store_display(space, argument, info.value()) ? 0 : -OK_EFAULT;
        }
        case OK_DISPLAY_IOC_CREATE_BUFFER:
        {
            ok_display_buffer_request buffer{};
            if (!load(space, argument, buffer))
            {
                return -OK_EFAULT;
            }
            if (buffer.size != sizeof(buffer))
            {
                return -OK_EINVAL;
            }
            auto reserved = seat.reserve_buffer(pid, display, buffer.width, buffer.height, buffer.format, buffer.flags);
            if (!reserved)
            {
                return error(reserved.status());
            }
            auto& record = *reserved.value();
            auto storage = allocate_storage(record.length, process.credentials().euid, process.credentials().egid);
            if (!storage)
            {
                seat.cancel_buffer(record);
                return error(storage.status());
            }
            static_cast<void>(seat.commit_buffer(record, storage.value()));
            buffer.handle = record.handle;
            buffer.pitch = record.pitch;
            buffer.length = record.length;
            buffer.offset = display::Seat::offset_of(record.handle);
            if (!store_display(space, argument, buffer))
            {
                static_cast<void>(seat.destroy_buffer(pid, display, record.handle, release_storage));
                return -OK_EFAULT;
            }
            return 0;
        }
        case OK_DISPLAY_IOC_DESTROY_BUFFER:
            if (argument > display::max_buffers)
            {
                return -OK_EINVAL;
            }
            return error(seat.destroy_buffer(pid, display, static_cast<u32>(argument), release_storage));
        case OK_DISPLAY_IOC_SET_MODE:
        {
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return error(now.status());
            }
            return error(seat.set_mode(pid, display, argument, now.value()));
        }
        case OK_DISPLAY_IOC_PRESENT:
        {
            ok_display_present present{};
            if (!load(space, argument, present))
            {
                return -OK_EFAULT;
            }
            if (present.size != sizeof(present))
            {
                return -OK_EINVAL;
            }
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return error(now.status());
            }
            auto result =
                seat.present(pid, display, present.handle, present.flags, now.value(), storage_page, present.scene);
            if (!result)
            {
                return error(result.status());
            }
            present.sequence = result.value().sequence;
            if (!store_display(space, argument, present))
            {
                return -OK_EFAULT;
            }
            if (!(present.flags & OK_DISPLAY_PRESENT_WAIT_VBLANK))
            {
                return 0;
            }
            const auto deadline = result.value().deadline_ns;
            return error(begin_sleep(
                kernel,
                pid,
                now.value(),
                {static_cast<i64>(deadline / 1'000'000'000u), static_cast<i64>(deadline % 1'000'000'000u)},
                true,
                complete
            ));
        }
        case OK_DISPLAY_IOC_WAIT_VBLANK:
        {
            if (!seat.has_scanout(display))
            {
                return -OK_ENXIO;
            }
            if (!seat.holds(pid))
            {
                return -OK_EACCES;
            }
            ok_display_vblank wait{};
            if (!load(space, argument, wait))
            {
                return -OK_EFAULT;
            }
            if (wait.size != sizeof(wait) || wait.flags)
            {
                return -OK_EINVAL;
            }
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return error(now.status());
            }
            if (!wait.sequence)
            {
                wait.sequence = seat.sequence_at(display, now.value()) + 1;
            }
            const auto deadline = seat.deadline_of(display, wait.sequence);
            if (!deadline)
            {
                return error(deadline.status());
            }
            wait.timestamp_ns = deadline.value();
            if (!store_display(space, argument, wait))
            {
                return -OK_EFAULT;
            }
            if (wait.timestamp_ns <= now.value())
            {
                return 0;
            }
            return error(begin_sleep(
                kernel,
                pid,
                now.value(),
                {static_cast<i64>(wait.timestamp_ns / 1'000'000'000u),
                 static_cast<i64>(wait.timestamp_ns % 1'000'000'000u)},
                true,
                complete
            ));
        }
        default:
            return -OK_ENOTTY;
    }
}

// Seat0's state (the lease, dumb buffers, present and vblank, the input
// queues) is big kernel lock state (docs/modules/locking.md): every path
// below runs under it. The descriptor calls reach it through bail-outs (the
// route sends display, input and seat descriptors to the lock), the step
// pass through housekeeping, retirement through process teardown.
//
// Blocking reads and polls wait on the channel (device_read, node key). The
// service pass and a poll owner checking timeout publish readiness through
// serviced_ns. Time alone never makes a parked wait ready without a wake.
// The owed mark distinguishes an in-flight wake from a lost one.
constinit u64 serviced_ns{};

void update_service_due()
{
    const auto& seat = display::seat();
    const bool due = seat.holder() || seat.retirement_pending();
    service_due.store(due, std::memory_order_release);
}

u64 node_key(fs::DisplayNode node)
{
    return (u64{static_cast<u8>(node.kind)} << 8) | node.index;
}

bool node_readable(display::SeatPid pid, fs::DisplayNode node, u64 now)
{
    const auto& seat = display::seat();
    return node.kind == fs::DisplayNodeKind::display ? seat.display_readable(pid, node.index, now)
                                                     : seat.input_readable(pid, node.index);
}

// Wakes the readers and polls of one node. `all`: every node with a device
// (a lease change), otherwise only the readable ones.
void wake_node(Kernel& kernel, fs::DisplayNode node, bool all, sched::WakeSource source)
{
    const auto& seat = display::seat();
    const bool present =
        node.kind == fs::DisplayNodeKind::display ? seat.has_scanout(node.index) : seat.has_input(node.index);
    if (!present)
    {
        return;
    }
    if (!all && !node_readable(seat.holder(), node, serviced_ns))
    {
        return;
    }
    auto& scheduler = kernel.scheduler();
    sched::OwedWakeBatch owed{scheduler.owed_wakes()};
    owed.owe(static_cast<u8>(sched::ThreadWaitReason::device_read), node_key(node));
    scheduler.wake_waiters(sched::ThreadWaitReason::device_read, node_key(node), source);
}

// Retirement and read-side revocation can end a lease between passes.
constinit display::SeatPid last_holder{};
constinit u64 last_generation{};

bool seat_changed()
{
    const auto& seat = display::seat();
    return last_holder != seat.holder() || last_generation != seat.generation();
}

void wake_nodes(Kernel& kernel)
{
    const auto& seat = display::seat();
    const bool all = seat_changed();
    if (!all && !seat.holder())
    {
        return;
    }
    if (all)
    {
        publish_seat_inputs(seat.holder() != 0);
    }
    last_holder = seat.holder();
    last_generation = seat.generation();
    for (u32 index = 0; index < display::max_scanouts; ++index)
    {
        wake_node(
            kernel,
            {fs::DisplayNodeKind::display, index},
            all,
            all ? sched::WakeSource::thread : sched::WakeSource::timer
        );
    }
    for (u32 index = 0; index < display::max_inputs; ++index)
    {
        const auto source = all                                ? sched::WakeSource::thread
                            : seat.input_from_interrupt(index) ? sched::WakeSource::interrupt
                                                               : sched::WakeSource::poll;
        wake_node(kernel, {fs::DisplayNodeKind::input, index}, all, source);
    }
}

void report_revocation(display::SeatPid pid)
{
    if (!pid)
    {
        return;
    }
    emit("OK_SEAT_REVOKE scope=hardware reason=rescue-chord pid=");
    emit_number(pid);
    emit(display::rescue_input_lent() ? " rescue_input=lent\n" : " rescue_input=returned\n");
}

// Parks the caller on its node's channel; the read re-dispatches when the
// service pass wakes it. Under the kernel lock, as the pass is, so no wake
// falls between the empty read and the link.
i64 park_read(Kernel& kernel, fs::DisplayNode node, bool& complete)
{
    auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::device_read, node_key(node));
    if (!ticket)
    {
        return error(ticket.status());
    }
    complete = false;
    return -OK_EAGAIN; // Replaced by the re-dispatched read.
}
} // namespace

Result<u64> display_service(Kernel& kernel)
{
    smp::check_bkl("display.service");
    auto& seat = display::seat();
    if (!seat.holder() && !seat.retirement_pending() && !seat_changed() && !display_service_due()
        && !interrupt::seat_work_pending.load(std::memory_order_acquire))
    {
        // Deadline expiry still needs a sample after the other services.
        return arch::monotonic_nanoseconds();
    }
#ifdef OK_SERVICE_POINT
    OK_SERVICE_POINT(display);
#endif
    // The CPU servicing the seat takes the marks. Racing posts survive for the next pass.
    {
        const interrupt::SeatPostLock::Guard guard(interrupt::seat_post_lock);
        interrupt::seat_work_pending.store(0, std::memory_order_release);
    }
    if (seat.holder() || seat.retirement_pending())
    {
        const auto start = arch::monotonic_nanoseconds();
        if (!start)
        {
            return start.status();
        }
        if (start.value() > serviced_ns)
        {
            serviced_ns = start.value();
        }
        seat.service(serviced_ns);
    }
    display::reclaim_rescue_console();
    report_revocation(seat.take_revocation());
    // Device polling may cross a vblank and a later poll timeout.
    const auto end = arch::monotonic_nanoseconds();
    if (!end)
    {
        return end.status();
    }
    if (end.value() > serviced_ns)
    {
        serviced_ns = end.value();
    }
    wake_nodes(kernel);
    update_service_due();
    return end;
}

void display_poll_timeout(Kernel& kernel, u64 now)
{
    smp::check_bkl("display.poll");
    const auto& seat = display::seat();
    if (!seat.holder() || now <= serviced_ns)
    {
        return;
    }
    // A channel wake may have removed the poll's deadline before vblank.
    const auto previous = serviced_ns;
    serviced_ns = now;
    for (u32 index = 0; index < display::max_scanouts; ++index)
    {
        const fs::DisplayNode node{fs::DisplayNodeKind::display, index};
        if (!node_readable(seat.holder(), node, previous))
        {
            wake_node(kernel, node, false, sched::WakeSource::timer);
        }
    }
}

bool display_service_due()
{
    return service_due.load(std::memory_order_acquire);
}

u64 display_node_wait_key(fs::DisplayNode node)
{
    return node.kind == fs::DisplayNodeKind::display || node.kind == fs::DisplayNodeKind::input ? node_key(node) : 0;
}

bool display_poll_events(Kernel& kernel, sched::ProcessId pid, u16 description_id, u16 requested, u16& events)
{
    const auto* description = kernel.scheduler().referenced_description(description_id);
    if (!description || !description->node)
    {
        return false;
    }
    return display_poll_events(pid, description->node->display_node(), requested, events);
}

bool display_poll_events(sched::ProcessId pid, fs::DisplayNode node, u16 requested, u16& events)
{
    if (node.kind == fs::DisplayNodeKind::none)
    {
        return false;
    }
    events = 0;
    if (node.kind == fs::DisplayNodeKind::seat)
    {
        return true; // No readable or writable data.
    }
    auto& seat = display::seat();
    const bool present =
        node.kind == fs::DisplayNodeKind::display ? seat.has_scanout(node.index) : seat.has_input(node.index);
    smp::check_bkl("display.poll");
    if (!present)
    {
        events = OK_POLLERR;
    }
    // A revoked owner has one event left to read on each display, none on input.
    else if (
        !seat.holds(pid) && (node.kind != fs::DisplayNodeKind::display || !seat.revocation_pending(pid, node.index))
    )
    {
        events = OK_POLLERR;
    }
    else if ((requested & OK_POLLIN) && node_readable(pid, node, serviced_ns))
    {
        events = OK_POLLIN;
    }
    return true;
}

bool display_ioctl(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool& complete,
    i64& result
)
{
    const auto target = target_of(kernel, a[0]);
    if (target.node.kind != fs::DisplayNodeKind::none)
    {
        smp::check_bkl("display.ioctl");
    }
    switch (target.node.kind)
    {
        case fs::DisplayNodeKind::seat:
            // A lease change makes every node of the former holder ready (POLLERR).
            result = seat_control(kernel, process, a[1], a[2]);
            update_service_due();
            if (!display::seat().holder())
            {
                publish_seat_inputs(false);
            }
            wake_nodes(kernel);
            return true;
        case fs::DisplayNodeKind::display:
            // A mode change queues its event now.
            result = display_control(kernel, process, target.node.index, a[1], a[2], complete);
            wake_nodes(kernel);
            return true;
        case fs::DisplayNodeKind::input:
        {
            auto& space = process.resources().native_space;
            if (a[1] == OK_INPUT_IOC_GET_AXIS)
            {
                ok_input_axis_info request{};
                if (!load(space, a[2], request))
                {
                    result = -OK_EFAULT;
                }
                else if (request.size != sizeof(request))
                {
                    result = -OK_EINVAL;
                }
                else if (auto axis = display::seat().input_axis(target.node.index, request.axis); !axis)
                {
                    result = error(axis.status());
                }
                else
                {
                    result = store_display(space, a[2], axis.value()) ? 0 : -OK_EFAULT;
                }
                return true;
            }
            if (a[1] != OK_INPUT_IOC_GET_INFO)
            {
                result = -OK_ENOTTY;
                return true;
            }
            auto info = display::seat().input_info(target.node.index);
            u32 size{};
            if (!info)
            {
                result = error(info.status());
            }
            else if (!load(space, a[2], size))
            {
                result = -OK_EFAULT;
            }
            else if (size != sizeof(ok_input_device_info))
            {
                result = -OK_EINVAL;
            }
            else
            {
                result = store_display(space, a[2], info.value()) ? 0 : -OK_EFAULT;
            }
            return true;
        }
        case fs::DisplayNodeKind::none:
            break;
    }
    return false;
}

bool display_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool& complete,
    i64& result
)
{
    const auto target = target_of(kernel, a[0]);
    if (target.node.kind == fs::DisplayNodeKind::none)
    {
        return false;
    }
    smp::check_bkl("display.read");
    if (!target.description->readable)
    {
        result = -OK_EBADF;
        return true;
    }
    auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        result = error(now.status());
        return true;
    }
    auto& space = process.resources().native_space;
    // Copies up to `limit` events out through the `chunk` buffer, refilling
    // it while the queue has more, so the stack holds one chunk however deep
    // the queue is (seat0's input queue is 8 KiB). Only an empty first read
    // parks or fails; a later empty or failed read ends the call with what
    // was copied, and the next read reports it.
    auto deliver = [&](auto& chunk, usize limit, auto read)
    {
        using Event = typename std::remove_reference_t<decltype(chunk)>::value_type;
        const usize wanted = a[2] / sizeof(Event) < limit ? a[2] / sizeof(Event) : limit;
        if (!wanted)
        {
            return i64{-OK_EINVAL};
        }
        if (!uaccess::user_range(space, a[1], wanted * sizeof(Event), true))
        {
            return i64{-OK_EFAULT};
        }
        usize copied = 0;
        while (copied < wanted)
        {
            const usize step = wanted - copied < chunk.size() ? wanted - copied : chunk.size();
            auto count = read(std::span<Event>{chunk.data(), step});
            if (const auto revoked = display::seat().take_revocation())
            {
                display::reclaim_rescue_console();
                report_revocation(revoked);
                wake_nodes(kernel);
                update_service_due();
            }
            if (!count && copied)
            {
                break;
            }
            if (!count && count.status().code() == StatusCode::would_block
                && !(target.description->flags & posix::o_NONBLOCK))
            {
                return park_read(kernel, target.node, complete);
            }
            if (!count)
            {
                return error(count.status());
            }
            if (!uaccess::copy_to_user(
                    space,
                    a[1] + copied * sizeof(Event),
                    chunk.data(),
                    count.value() * sizeof(Event)
                ))
            {
                return i64{-OK_EFAULT};
            }
            copied += count.value();
            if (count.value() < step)
            {
                break;
            }
        }
        return static_cast<i64>(copied * sizeof(Event));
    };
    switch (target.node.kind)
    {
        case fs::DisplayNodeKind::display:
        {
            std::array<ok_display_event, display::display_event_capacity> events{};
            result = deliver(
                events,
                events.size(),
                [&](std::span<ok_display_event> out)
                {
                    auto count =
                        display::seat().read_display_events(process.pid(), target.node.index, now.value(), out);
                    // Consuming the event can expose POLLERR even if the copy faults.
                    if (count && count.value() && out[0].type == OK_DISPLAY_EVENT_LEASE_REVOKED)
                    {
                        wake_node(kernel, target.node, true, sched::WakeSource::thread);
                    }
                    return count;
                }
            );
            return true;
        }
        case fs::DisplayNodeKind::input:
        {
            std::array<ok_input_event, input_read_chunk> events{};
            result = deliver(
                events,
                display::input_queue_capacity,
                [&](std::span<ok_input_event> out)
                { return display::seat().read_input(process.pid(), target.node.index, now.value(), out); }
            );
            return true;
        }
        default:
            result = -OK_EINVAL;
            return true;
    }
}

bool display_mmap(
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& target,
    const std::array<uptr, 6>& a,
    i64& result
)
{
    if ((a[3] & posix::map_ANONYMOUS) || !target || !target->used || !target->node)
    {
        return false;
    }
    const auto node = target->node->display_node();
    if (node.kind == fs::DisplayNodeKind::none)
    {
        return false;
    }
    smp::check_bkl("display.mmap");
    if (node.kind != fs::DisplayNodeKind::display || !(a[3] & posix::map_SHARED))
    {
        result = -OK_ENODEV;
        return true;
    }
    if (!target->readable || ((a[2] & posix::prot_WRITE) && !target->writable))
    {
        result = -OK_EACCES;
        return true;
    }
    auto buffer = display::seat().mapped_buffer(process.pid(), node.index, a[5], a[1]);
    if (!buffer)
    {
        result = error(buffer.status());
        return true;
    }
    // The buffer's file offset is zero; the descriptor offset only names it.
    auto mapped = native_mmap(
        process.resources(),
        a[0],
        a[1],
        a[2],
        a[3],
        a[4],
        0,
        nullptr,
        buffer.value()->length,
        decode(buffer.value()->storage),
        true,
        {},
        process.credential_word(sched::ProcessControlBlock::CredentialWord::euid) == 0
    );
    result = mapped ? static_cast<i64>(mapped.value()) : error(mapped.status());
    return true;
}

Status retire_display_owner(sched::ProcessId pid)
{
    smp::check_bkl("display.retire");
    Status scanout{}, input{};
    const auto status = display::seat().retire(pid, release_storage, &scanout, &input);
    update_service_due();
    const auto report = [&](const char* message, Status deferred)
    {
        if (!deferred)
        {
            emit(message);
            emit_number(pid);
            emit(" status=");
            emit_number(static_cast<u32>(deferred.code()));
            emit("\n");
        }
    };
    report("OK_SEAT_BLANK_RETRY pid=", scanout);
    report("OK_SEAT_INPUT_RETRY pid=", input);
    if (!display::seat().holder())
    {
        publish_seat_inputs(false);
    }
    display::reclaim_rescue_console();
    return status;
}
} // namespace runtime_detail
} // namespace ok::user::native

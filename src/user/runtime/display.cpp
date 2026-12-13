// Display, input and seat descriptors (docs/modules/display-input.md): ioctl,
// read and mmap on /dev/displayN, /dev/input/eventN and /dev/seat0 for native
// programs, dumb buffer storage and the seat0 retirement of an exiting process.
#include "private.hpp"

#include "ok/display/seat.hpp"
#include "ok/user/native_sleep.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
using display::BufferStorage;

// Dumb buffers are sealed shared-memory files of the native page pool, which
// draws from the kernel frame allocator: mapped with the memfd mapping path,
// retired by the file table once the last alias is unmapped.
BufferStorage encode(SharedFileHandle handle)
{
    return {{handle.owner, handle.generation, handle.slot}};
}
SharedFileHandle decode(const BufferStorage &storage)
{
    return {storage.words[0], storage.words[1], static_cast<u16>(storage.words[2])};
}

Result<BufferStorage> allocate_storage(usize length, u32 uid, u32 gid)
{
    if (!shared_files.ready()) return Status::not_initialized("dumb buffers need the native page pool");
    auto reservation = shared_files.reserve("display-buffer", uid, gid);
    if (!reservation) return reservation.status();
    auto published = reservation.value().publish();
    if (!published) return published.status();
    const auto handle = published.value();
    auto status = shared_files.initialize_size(handle, length);
    if (status)
        status = shared_files.add_seals(handle, SharedMemoryFiles::seal_shrink | SharedMemoryFiles::seal_grow |
                                                    SharedMemoryFiles::seal_seal);
    if (!status)
    {
        static_cast<void>(shared_files.release_description(handle));
        return status;
    }
    return encode(handle);
}

Status release_storage(const BufferStorage &storage)
{
    return shared_files.release_description(decode(storage));
}

const std::byte *storage_page(const BufferStorage &storage, usize index)
{
    auto frame = shared_files.page(decode(storage), index);
    return frame ? reinterpret_cast<const std::byte *>(frame.value().address) : nullptr;
}

bool alive(Kernel &kernel, display::SeatPid pid)
{
    const auto *process = kernel.scheduler().find(pid);
    return process && process->state() != sched::ProcessState::zombie &&
           process->state() != sched::ProcessState::exited;
}

struct Target
{
    fs::DisplayNode node{};
    const sched::OpenFileDescription *description{nullptr};
};

Target target_of(Kernel &kernel, sched::ProcessControlBlock &process, uptr fd)
{
    if (static_cast<__INTPTR_TYPE__>(fd) < 0 || fd >= sched::max_process_fds) return {};
    const auto *slot = process.fd_table().entry(static_cast<i32>(fd));
    const auto *description = slot && slot->used ? kernel.scheduler().open_description(slot->description) : nullptr;
    if (!description || !description->used || !description->node) return {};
    return {description->node->display_node(), description};
}

template <typename T> bool load(const hw::AddressSpace &space, uptr address, T &value)
{
    return static_cast<bool>(hw::copy_from_user(space, &value, address, sizeof(value)));
}
template <typename T> bool store(const hw::AddressSpace &space, uptr address, const T &value)
{
    return static_cast<bool>(hw::copy_to_user(space, address, &value, sizeof(value)));
}

i64 seat_control(Kernel &kernel, sched::ProcessControlBlock &process, uptr request, uptr argument)
{
    auto &space = process.resources().native_space;
    auto &seat = display::seat();
    if (request == OK_SEAT_IOC_RELEASE)
    {
        const auto status = seat.release(process.pid());
        display::reclaim_rescue_console();
        return error(status);
    }
    if (request != OK_SEAT_IOC_ACQUIRE) return -OK_ENOTTY;
    ok_seat_lease lease{};
    if (!load(space, argument, lease)) return -OK_EFAULT;
    if (lease.size != sizeof(lease) || lease.version != OK_SEAT_UAPI_VERSION || lease.seat || lease.flags)
        return -OK_EINVAL;
    auto generation = seat.acquire(process.pid(), [&](display::SeatPid pid) { return alive(kernel, pid); });
    display::reclaim_rescue_console(); // A dead holder's displays, if any.
    if (!generation) return error(generation.status());
    lease.generation = generation.value();
    if (!store(space, argument, lease))
    {
        static_cast<void>(seat.release(process.pid()));
        return -OK_EFAULT;
    }
    return 0;
}

i64 display_control(Kernel &kernel, sched::ProcessControlBlock &process, u32 display, uptr request, uptr argument,
                    bool &complete)
{
    auto &space = process.resources().native_space;
    auto &seat = display::seat();
    const auto pid = process.pid();
    switch (request)
    {
    case OK_DISPLAY_IOC_GET_INFO:
    {
        auto info = seat.display_info(display);
        if (!info) return error(info.status());
        u32 size{};
        if (!load(space, argument, size)) return -OK_EFAULT;
        if (size != sizeof(ok_display_info)) return -OK_EINVAL;
        return store(space, argument, info.value()) ? 0 : -OK_EFAULT;
    }
    case OK_DISPLAY_IOC_CREATE_BUFFER:
    {
        ok_display_buffer_request buffer{};
        if (!load(space, argument, buffer)) return -OK_EFAULT;
        if (buffer.size != sizeof(buffer)) return -OK_EINVAL;
        auto reserved = seat.reserve_buffer(pid, display, buffer.width, buffer.height, buffer.format, buffer.flags);
        if (!reserved) return error(reserved.status());
        auto &record = *reserved.value();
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
        if (!store(space, argument, buffer))
        {
            static_cast<void>(seat.destroy_buffer(pid, display, record.handle, release_storage));
            return -OK_EFAULT;
        }
        return 0;
    }
    case OK_DISPLAY_IOC_DESTROY_BUFFER:
        if (argument > display::max_buffers) return -OK_EINVAL;
        return error(seat.destroy_buffer(pid, display, static_cast<u32>(argument), release_storage));
    case OK_DISPLAY_IOC_SET_MODE:
        return error(seat.set_mode(display, argument));
    case OK_DISPLAY_IOC_PRESENT:
    {
        ok_display_present present{};
        if (!load(space, argument, present)) return -OK_EFAULT;
        if (present.size != sizeof(present)) return -OK_EINVAL;
        auto now = arch::monotonic_nanoseconds();
        if (!now) return error(now.status());
        auto result = seat.present(pid, display, present.handle, present.flags, now.value(), storage_page);
        if (!result) return error(result.status());
        present.sequence = result.value().sequence;
        if (!store(space, argument, present)) return -OK_EFAULT;
        if (!(present.flags & OK_DISPLAY_PRESENT_WAIT_VBLANK)) return 0;
        const auto deadline = result.value().deadline_ns;
        return error(begin_sleep(kernel, pid, now.value(),
                                 {static_cast<i64>(deadline / 1'000'000'000u),
                                  static_cast<i64>(deadline % 1'000'000'000u)},
                                 true, complete));
    }
    case OK_DISPLAY_IOC_WAIT_VBLANK:
    {
        if (!seat.has_scanout(display)) return -OK_ENXIO;
        if (!seat.holds(pid)) return -OK_EACCES;
        ok_display_vblank wait{};
        if (!load(space, argument, wait)) return -OK_EFAULT;
        if (wait.size != sizeof(wait) || wait.flags) return -OK_EINVAL;
        auto now = arch::monotonic_nanoseconds();
        if (!now) return error(now.status());
        const auto current = seat.sequence_at(display, now.value());
        if (!wait.sequence) wait.sequence = current + 1;
        wait.timestamp_ns = seat.deadline_of(display, wait.sequence);
        if (!store(space, argument, wait)) return -OK_EFAULT;
        if (wait.timestamp_ns <= now.value()) return 0;
        return error(begin_sleep(kernel, pid, now.value(),
                                 {static_cast<i64>(wait.timestamp_ns / 1'000'000'000u),
                                  static_cast<i64>(wait.timestamp_ns % 1'000'000'000u)},
                                 true, complete));
    }
    default:
        return -OK_ENOTTY;
    }
}
} // namespace

bool display_ioctl(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a,
                   bool &complete, i64 &result)
{
    const auto target = target_of(kernel, process, a[0]);
    switch (target.node.kind)
    {
    case fs::DisplayNodeKind::seat:
        result = seat_control(kernel, process, a[1], a[2]);
        return true;
    case fs::DisplayNodeKind::display:
        result = display_control(kernel, process, target.node.index, a[1], a[2], complete);
        return true;
    case fs::DisplayNodeKind::input:
    {
        if (a[1] != OK_INPUT_IOC_GET_INFO)
        {
            result = -OK_ENOTTY;
            return true;
        }
        auto &space = process.resources().native_space;
        auto info = display::seat().input_info(target.node.index);
        u32 size{};
        if (!info) result = error(info.status());
        else if (!load(space, a[2], size)) result = -OK_EFAULT;
        else if (size != sizeof(ok_input_device_info)) result = -OK_EINVAL;
        else result = store(space, a[2], info.value()) ? 0 : -OK_EFAULT;
        return true;
    }
    case fs::DisplayNodeKind::none:
        break;
    }
    return false;
}

bool display_read(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, i64 &result)
{
    const auto target = target_of(kernel, process, a[0]);
    if (target.node.kind == fs::DisplayNodeKind::none) return false;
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
    auto &space = process.resources().native_space;
    auto deliver = [&](auto &events, auto read) {
        using Event = typename std::remove_reference_t<decltype(events)>::value_type;
        const usize wanted = a[2] / sizeof(Event) < events.size() ? a[2] / sizeof(Event) : events.size();
        if (!wanted) return i64{-OK_EINVAL};
        if (!hw::user_range(space, a[1], wanted * sizeof(Event), true)) return i64{-OK_EFAULT};
        auto count = read(std::span<Event>{events.data(), wanted});
        if (!count) return error(count.status());
        if (!hw::copy_to_user(space, a[1], events.data(), count.value() * sizeof(Event))) return i64{-OK_EFAULT};
        return static_cast<i64>(count.value() * sizeof(Event));
    };
    switch (target.node.kind)
    {
    case fs::DisplayNodeKind::display:
    {
        std::array<ok_display_event, display::display_event_capacity> events{};
        result = deliver(events, [&](std::span<ok_display_event> out) {
            return display::seat().read_display_events(process.pid(), target.node.index, now.value(), out);
        });
        return true;
    }
    case fs::DisplayNodeKind::input:
    {
        std::array<ok_input_event, display::input_queue_capacity> events{};
        result = deliver(events, [&](std::span<ok_input_event> out) {
            return display::seat().read_input(process.pid(), target.node.index, now.value(), out);
        });
        return true;
    }
    default:
        result = -OK_EINVAL;
        return true;
    }
}

bool display_mmap(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, i64 &result)
{
    if (a[3] & posix::map_ANONYMOUS) return false;
    const auto target = target_of(kernel, process, a[4]);
    if (target.node.kind == fs::DisplayNodeKind::none) return false;
    if (target.node.kind != fs::DisplayNodeKind::display || !(a[3] & posix::map_SHARED))
    {
        result = -OK_ENODEV;
        return true;
    }
    if (!target.description->readable || ((a[2] & posix::prot_WRITE) && !target.description->writable))
    {
        result = -OK_EACCES;
        return true;
    }
    auto buffer = display::seat().mapped_buffer(process.pid(), target.node.index, a[5], a[1]);
    if (!buffer)
    {
        result = error(buffer.status());
        return true;
    }
    // The buffer's file offset is zero; the descriptor offset only names it.
    auto mapped = native_mmap(process.resources(), a[0], a[1], a[2], a[3], a[4], 0, nullptr,
                              buffer.value()->length, decode(buffer.value()->storage));
    result = mapped ? static_cast<i64>(mapped.value()) : error(mapped.status());
    return true;
}

Status retire_display_owner(sched::ProcessId pid)
{
    const auto status = display::seat().retire(pid, release_storage);
    display::reclaim_rescue_console();
    return status;
}
} // namespace runtime_detail
} // namespace ok::user::native

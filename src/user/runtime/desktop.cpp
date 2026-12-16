// The Linux desktop ABI (docs/modules/desktop-abi.md): epoll instances and
// eventfd counters as descriptors, flock and mremap. Their table state is the
// scheduler's (sched/desktop.cpp, under ofd_table); epoll_wait runs the
// common readiness wait (wait.cpp) over an instance's registrations.
#include "private.hpp"

#include "ok/user/linux_desktop.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
struct DesktopTarget
{
    u16 id{sched::invalid_description};
    const sched::OpenFileDescription *description{};
};

DesktopTarget desktop_target(Kernel &kernel, const sched::ProcessControlBlock &process, i64 fd)
{
    if (fd < 0 || fd >= static_cast<i64>(sched::max_process_fds)) return {};
    const auto *slot = process.fd_table().entry(static_cast<i32>(fd));
    if (!slot || !slot->used) return {};
    const auto *description = kernel.scheduler().open_description(slot->description);
    if (!description || !description->used || !description->references) return {};
    return {slot->description, description};
}

// The file a flock names (Linux locks the inode): the node, the shared file,
// the pipe; any other description stands for itself.
u64 flock_key(u16 id, const sched::OpenFileDescription &description)
{
    if (description.node) return 0x1000000000000000ULL ^ static_cast<u64>(reinterpret_cast<uptr>(description.node));
    if (description.native_shared_file)
        return 0x2000000000000000ULL | (description.native_shared_file.generation << 16) |
               description.native_shared_file.slot;
    if (description.pipe != sched::invalid_description) return 0x3000000000000000ULL | description.pipe;
    return 0x4000000000000000ULL | id;
}
} // namespace

// Readiness of an eventfd (readable with a nonzero counter, writable below its
// maximum) or an epoll instance polled as a descriptor (never ready here:
// nested readiness is not evaluated; poll_channels gives it the retry timer).
bool desktop_poll_events(Kernel &kernel, u16 description_id, u16 &events)
{
    const auto *description = kernel.scheduler().open_description(description_id);
    if (!description || !description->references || !description->desktop) return false;
    events = 0;
    if (description->desktop.kind == sched::DesktopKind::eventfd)
    {
        auto ready = kernel.scheduler().eventfd_readiness(description_id);
        if (!ready) events = OK_POLLERR;
        else events = static_cast<u16>((ready.value().readable ? OK_POLLIN : 0) | (ready.value().writable ? OK_POLLOUT : 0));
    }
    return true;
}

// read and write of a desktop descriptor (both personalities): eventfd
// transfers one host-order u64; an epoll instance refuses both (EINVAL).
bool desktop_io(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, bool writing,
                bool &complete, i64 &result)
{
    const auto target = desktop_target(kernel, process, static_cast<i64>(a[0]));
    if (!target.description || !target.description->desktop) return false;
    if (target.description->desktop.kind != sched::DesktopKind::eventfd || a[2] < sizeof(u64))
    {
        result = -22;
        return true;
    }
    auto &space = process.resources().native_space;
    const bool park = !(target.description->flags & posix::o_NONBLOCK);
    if (writing)
    {
        u64 value{};
        if (!uaccess::copy_from_user(space, &value, a[1], sizeof(value)))
        {
            result = -14;
            return true;
        }
        const auto status = kernel.scheduler().eventfd_write(target.id, value, park);
        if (status.code() == StatusCode::would_block && park) complete = false;
        result = status ? static_cast<i64>(sizeof(value)) : error(status);
        return true;
    }
    if (!uaccess::user_range(space, a[1], sizeof(u64), true))
    {
        result = -14;
        return true;
    }
    auto value = kernel.scheduler().eventfd_read(target.id, park);
    if (!value)
    {
        if (value.status().code() == StatusCode::would_block && park) complete = false;
        result = error(value.status());
        return true;
    }
    const u64 counter = value.value();
    result = uaccess::copy_to_user(space, a[1], &counter, sizeof(counter)) ? static_cast<i64>(sizeof(counter)) : -14;
    return true;
}
} // namespace runtime_detail

i64 desktop_epoll_create(Kernel &kernel, sched::ProcessId pid, bool close_on_exec)
{
    if (!kernel.scheduler().find(pid)) return -3;
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::epoll);
    if (!handle) return error(handle.status());
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, false);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 desktop_epoll_control(Kernel &kernel, sched::ProcessId pid, i32 epfd, u32 operation, i32 fd, u32 events,
                          u64 data)
{
    auto *process = kernel.scheduler().find(pid);
    if (!process) return -3;
    const auto epoll = desktop_target(kernel, *process, epfd);
    const auto target = desktop_target(kernel, *process, fd);
    if (!epoll.description || !target.description) return -9;
    if (epoll.description->desktop.kind != sched::DesktopKind::epoll || epfd == fd) return -22;
    // Nesting an epoll instance is not supported; Linux ep_insert refuses
    // files without poll (regular files and memfds) with EPERM.
    if (target.description->desktop.kind == sched::DesktopKind::epoll) return -22;
    if (target.description->native_shared_file) return -1;
    if (target.description->node && target.description->node->display_node().kind == fs::DisplayNodeKind::none)
        if (auto metadata = target.description->node->query_metadata();
            metadata && (metadata.value().type == fs::NodeType::regular || metadata.value().type == fs::NodeType::directory))
            return -1;
    // Edge-triggered and exclusive wakeups are not implemented (level only);
    // EPOLLWAKEUP needs a capability Linux silently drops without.
    if (operation != 2 && (events & (0x80000000u | 0x10000000u))) return -22;
    const u32 accepted = events & ~0x20000000u;
    const auto status = kernel.scheduler().epoll_control(epoll.id, operation, target.id, fd, accepted, data);
    if (status.code() == StatusCode::not_found) return -2;
    if (status.code() == StatusCode::already_exists) return -17;
    if (status.code() == StatusCode::no_space) return -28;
    return status ? 0 : error(status);
}

i64 desktop_epoll_wait(Kernel &kernel, sched::ProcessId pid, i32 epfd, PollRequest timing, EpollOutput layout,
                       bool &complete)
{
    auto *process = kernel.scheduler().find(pid);
    if (!process) return -3;
    const auto epoll = desktop_target(kernel, *process, epfd);
    if (!epoll.description) return -9;
    if (epoll.description->desktop.kind != sched::DesktopKind::epoll) return -22;
    if (!layout.capacity || layout.capacity > 0x7fffffffu / 16) return -22;
    if (!uaccess::user_range(process->resources().native_space, timing.output, layout.capacity * layout.record_bytes,
                             true))
        return -14;
    std::array<sched::EpollEntry, sched::max_epoll_entries> entries{};
    auto count = kernel.scheduler().epoll_registrations(epoll.id, entries);
    if (!count) return error(count.status());
    std::array<ok_pollfd, sched::max_epoll_entries> descriptors{};
    std::array<u16, sched::max_epoll_entries> descriptions{};
    std::array<u64, sched::max_epoll_entries> data{};
    std::array<u32, sched::max_epoll_entries> events{};
    for (usize index = 0; index < count.value(); ++index)
    {
        const auto &entry = entries[index];
        // EPOLLIN/PRI/OUT/RDNORM/RDBAND/WRNORM/WRBAND are poll's bits.
        descriptors[index] = {entry.fd, static_cast<i16>(entry.events & 0x3c7u), 0};
        descriptions[index] = entry.description;
        data[index] = entry.data;
        events[index] = entry.events;
    }
    timing.descriptors = {descriptors.data(), count.value()};
    timing.linux_events = true;
    timing.read_normal = 0x40;  // EPOLLRDNORM
    timing.write_normal = 0x100; // EPOLLWRNORM
    layout.epoll = epoll.id;
    layout.descriptions = {descriptions.data(), count.value()};
    layout.data = {data.data(), count.value()};
    layout.events = {events.data(), count.value()};
    timing.epoll = layout;
    return begin_poll(kernel, pid, timing, complete);
}

i64 desktop_eventfd(Kernel &kernel, sched::ProcessId pid, u64 initial, bool close_on_exec, bool nonblocking,
                    bool semaphore)
{
    if (!kernel.scheduler().find(pid)) return -3;
    auto handle = kernel.scheduler().create_desktop_object(sched::DesktopKind::eventfd, initial, semaphore);
    if (!handle) return error(handle.status());
    auto fd = kernel.posix().install_desktop(handle.value(), close_on_exec, nonblocking);
    return fd ? static_cast<i64>(fd.value()) : error(fd.status());
}

i64 desktop_flock(Kernel &kernel, sched::ProcessId pid, i32 fd, u32 operation, bool nonblocking, bool &complete)
{
    auto *process = kernel.scheduler().find(pid);
    if (!process) return -3;
    const auto target = desktop_target(kernel, *process, fd);
    if (!target.description) return -9;
    if (operation != 1 && operation != 2 && operation != 8) return -22;
    const bool park = !nonblocking && operation != 8;
    const auto status = kernel.scheduler().flock(flock_key(target.id, *target.description), target.id, operation, park);
    if (status.code() == StatusCode::would_block)
    {
        if (park) complete = false; // Re-dispatched when a holder unlocks.
        return -11;                 // EWOULDBLOCK
    }
    return status ? 0 : error(status);
}

i64 desktop_mremap(Kernel &kernel, sched::ProcessId pid, uptr address, usize old_size, usize new_size, bool may_move)
{
    auto *process = kernel.scheduler().find(pid);
    if (!process) return -3;
    auto moved = native_mremap(process->resources(), address, old_size, new_size, may_move);
    if (!moved)
    {
        if (moved.status().code() == StatusCode::fault) return -14;
        return error(moved.status());
    }
    return static_cast<i64>(moved.value());
}
} // namespace ok::user::native

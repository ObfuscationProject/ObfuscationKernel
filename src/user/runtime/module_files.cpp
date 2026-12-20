// Module files (docs/modules/module-files.md): ioctl, read, write and poll
// on descriptors that name a native module's file, for both personalities
// (the Linux adapter forwards ioctl here and reaches read and write through
// the shared native calls). Each call pins its descriptor, takes a reference
// on the file and calls the module with no kernel lock held; the module
// serializes itself.
#include "private.hpp"

#include "ok/fs/module_file_table.hpp"

#include <optional>

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
struct ModuleTarget
{
    std::optional<sched::PinnedDescription> pin{};
    [[nodiscard]] bool named() const { return pin && pin->get(); }
    const sched::OpenFileDescription *description{};
    sched::ModuleFileHandle handle{};
};

ModuleTarget module_target(Kernel &kernel, sched::ProcessControlBlock &process, uptr fd)
{
    ModuleTarget target{};
    if (static_cast<__INTPTR_TYPE__>(fd) < 0 || fd >= sched::max_process_fds) return target;
    // Peek first: only a module file takes the pin's reference.
    const auto *slot = process.fd_table().entry(static_cast<i32>(fd));
    const auto *peek = slot && slot->used ? kernel.scheduler().open_description(slot->description) : nullptr;
    if (!peek || !peek->module_file) return target;
    // A sibling thread may close the slot meanwhile: the pin holds it.
    target.pin.emplace(kernel.scheduler().pin_descriptor(process.resources(), static_cast<i32>(fd), true));
    target.description = target.pin->get();
    if (target.description && target.description->used) target.handle = target.description->module_file;
    return target;
}

ModuleCall module_call(Kernel &kernel, sched::ProcessControlBlock &process, const sched::OpenFileDescription &open)
{
    const auto *thread = kernel.scheduler().current_thread();
    const auto &identity = process.credentials();
    return {&process.resources().native_space,
            static_cast<u32>(process.pid()),
            thread ? static_cast<u32>(thread->tid) : 0U,
            identity.uid,
            identity.gid,
            identity.euid,
            identity.egid,
            (process.resources().personality == sched::UserPersonality::linux ? module_call_linux : 0U) |
                ((open.flags & posix::o_NONBLOCK) ? module_call_nonblock : 0U),
            0};
}

constexpr i64 eagain = -OK_EAGAIN;
} // namespace

bool module_file_ioctl(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a,
                       i64 &result)
{
    auto target = module_target(kernel, process, a[0]);
    if (!target.named()) return false;
    if (!target.handle)
    {
        result = -OK_EBADF;
        return true;
    }
    auto file = fs::kernel_module_files.acquire(target.handle);
    if (!file)
    {
        result = -OK_EBADF;
        return true;
    }
    const auto call = module_call(kernel, process, *target.description);
    result = file.value()->operations->ioctl(*file.value(), call, static_cast<u32>(a[1]), a[2]);
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    return true;
}

bool module_file_io(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, bool writing,
                    bool &complete, i64 &result)
{
    auto target = module_target(kernel, process, a[0]);
    if (!target.named()) return false;
    if (!target.handle || (writing ? !target.description->writable : !target.description->readable))
    {
        result = -OK_EBADF;
        return true;
    }
    auto file = fs::kernel_module_files.acquire(target.handle);
    if (!file)
    {
        result = -OK_EBADF;
        return true;
    }
    const auto call = module_call(kernel, process, *target.description);
    const bool park = !writing && !(target.description->flags & posix::o_NONBLOCK);
    u64 position = 0; // Module files are streams (module-files.md).
    auto &operations = *file.value()->operations;
    const auto transfer = [&] {
        return writing ? operations.write(*file.value(), call, a[1], a[2], position)
                       : operations.read(*file.value(), call, a[1], a[2], position);
    };
    result = transfer();
    if (park && result == eagain)
    {
        // Link the wait, then ask again: a wake between the module's first
        // -EAGAIN and the link is seen by the second read (spec 4.3 A3).
        auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::device_read,
                                                               fs::module_file_wait_key(target.handle));
        if (!ticket) result = error(ticket.status());
        else if ((result = transfer()) == eagain) complete = false; // The re-dispatched read replaces it.
        else static_cast<void>(kernel.scheduler().complete_wait(ticket.value(), sched::WaitCompletion::cancelled));
    }
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    return true;
}

bool module_file_mmap(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, i64 &result)
{
    if (a[3] & posix::map_ANONYMOUS) return false;
    const auto target = module_target(kernel, process, a[4]);
    if (!target.named()) return false;
    result = -OK_ENODEV; // Driver-backed mappings are GPU plan row 15 (module-files.md).
    return true;
}

u64 module_file_wait_key(const sched::OpenFileDescription &description)
{
    return description.module_file ? fs::module_file_wait_key(description.module_file) : 0;
}

bool module_file_poll_events(Kernel &kernel, u16 description_id, u16 &events)
{
    const auto *description = kernel.scheduler().open_description(description_id);
    if (!description || !description->references || !description->module_file) return false;
    auto file = fs::kernel_module_files.acquire(description->module_file);
    if (!file)
    {
        events = OK_POLLERR | OK_POLLHUP;
        return true;
    }
    const u32 mask = file.value()->operations->poll(*file.value(), nullptr);
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    events = static_cast<u16>(mask & (OK_POLLIN | OK_POLLOUT | OK_POLLERR | OK_POLLHUP | module_poll_pri));
    return true;
}
} // namespace runtime_detail
} // namespace ok::user::native

// Module files (ok/core/module_files.hpp, docs/modules/module-files.md): the
// exported calls over the kernel's module file table, the calling process's
// address space and descriptor table.

#include "ok/core/module_files.hpp"

#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/user/uaccess.hpp"

namespace ok
{
namespace
{
namespace hw = arch::execution;
constinit posix::PosixService *bound_posix{};
constinit sched::SchedulerState *bound_scheduler{};
static_assert(fs::module_slot_capacity == max_native_modules);

Result<u16> owner_slot(const NativeModuleContext &context)
{
    auto slot = native_module_loader().memory_slot(context);
    if (!slot) return slot.status();
    return static_cast<u16>(slot.value());
}

const hw::AddressSpace *space_of(const ModuleCall &call)
{
    return static_cast<const hw::AddressSpace *>(call.space);
}
} // namespace

void bind_module_files(posix::PosixService &posix, sched::SchedulerState &scheduler)
{
    bound_posix = &posix;
    bound_scheduler = &scheduler;
}

// ---- Row 12 -------------------------------------------------------------------

Result<ModuleCharRegion *> native_module_register_chrdev(const NativeModuleContext &context, u32 major,
                                                         u32 first_minor, u32 count, std::string_view name,
                                                         ModuleFileOperations &operations, void *driver_data)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.register_region(owner.value(), major, first_minor, count, name, operations,
                                                   driver_data);
}

Status native_module_unregister_chrdev(const NativeModuleContext &context, ModuleCharRegion *region)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.unregister_region(owner.value(), region);
}

u32 native_module_chrdev_major(const ModuleCharRegion *region)
{
    auto major = fs::kernel_module_files.region_major(region);
    return major ? major.value() : 0;
}

Status native_module_chrdev_add_node(const NativeModuleContext &context, ModuleCharRegion *region, u32 minor,
                                     std::string_view path, u32 mode)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.add_node(owner.value(), region, minor, path, mode);
}

Status native_module_chrdev_remove_node(const NativeModuleContext &context, ModuleCharRegion *region, u32 minor)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.remove_node(owner.value(), region, minor);
}

void native_module_file_wake(ModuleFile *file)
{
    auto handle = fs::kernel_module_files.handle_of(file);
    if (!handle || !bound_scheduler) return;
    bound_scheduler->wake_waiters(sched::ThreadWaitReason::device_read,
                                           fs::module_file_wait_key(handle.value()));
}

// ---- Row 13 -------------------------------------------------------------------

Status native_module_copy_from_user(const ModuleCall &call, void *destination, uptr source, usize size)
{
    const auto *space = space_of(call);
    if (!space) return Status::fault("module call has no user address space");
    if (size == 0) return Status::success();
    if (!destination) return Status::invalid_argument("copy destination is null");
    return user::uaccess::copy_from_user(*space, destination, source, size);
}

Status native_module_copy_to_user(const ModuleCall &call, uptr destination, const void *source, usize size)
{
    const auto *space = space_of(call);
    if (!space) return Status::fault("module call has no user address space");
    if (size == 0) return Status::success();
    if (!source) return Status::invalid_argument("copy source is null");
    return user::uaccess::copy_to_user(*space, destination, source, size);
}

namespace
{
bool scalar_size(uptr address, usize size)
{
    return (size == 1 || size == 2 || size == 4 || size == 8) && address % size == 0;
}
} // namespace

Status native_module_get_user(const ModuleCall &call, uptr source, void *value, usize size)
{
    if (!scalar_size(source, size)) return Status::invalid_argument("get_user takes an aligned 1, 2, 4 or 8 bytes");
    return native_module_copy_from_user(call, value, source, size);
}

Status native_module_put_user(const ModuleCall &call, uptr destination, const void *value, usize size)
{
    if (!scalar_size(destination, size))
        return Status::invalid_argument("put_user takes an aligned 1, 2, 4 or 8 bytes");
    return native_module_copy_to_user(call, destination, value, size);
}

bool native_module_user_range(const ModuleCall &call, uptr address, usize size, bool write)
{
    const auto *space = space_of(call);
    return space && hw::user_range(*space, address, size, write);
}

// ---- Row 14 -------------------------------------------------------------------

Result<ModuleFile *> native_module_anon_file_create(const NativeModuleContext &context,
                                                    ModuleFileOperations &operations, void *private_data, u32 flags,
                                                    std::string_view name)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.create_anonymous(owner.value(), operations, private_data, flags, name);
}

Result<i32> native_module_file_install(const ModuleCall &call, ModuleFile *file, u32 fd_flags)
{
    if (!bound_posix) return Status::not_initialized("module files are not bound");
    if (fd_flags & ~0x080000U) return Status::invalid_argument("install takes only O_CLOEXEC");
    auto handle = fs::kernel_module_files.handle_of(file);
    if (!handle) return handle.status();
    if (static_cast<u32>(bound_posix->getpid()) != call.pid)
        return Status::denied("install names a process other than the caller");
    // The description's own reference.
    if (auto status = fs::kernel_module_files.reference(file); !status) return status;
    auto installed = bound_posix->install_module_file(handle.value(), file->flags, (fd_flags & 0x080000U) != 0);
    if (!installed)
    {
        static_cast<void>(fs::kernel_module_files.put(file));
        return installed.status();
    }
    return static_cast<i32>(installed.value());
}

Result<ModuleFile *> native_module_file_get(const ModuleCall &call, i32 fd, const ModuleFileOperations *expected)
{
    if (!bound_posix) return Status::not_initialized("module files are not bound");
    if (static_cast<u32>(bound_posix->getpid()) != call.pid)
        return Status::denied("fget names a process other than the caller");
    auto handle = bound_posix->module_file_of(fd);
    if (!handle) return handle.status();
    auto file = fs::kernel_module_files.acquire(handle.value());
    if (!file) return file.status();
    if (expected && file.value()->operations != expected)
    {
        static_cast<void>(fs::kernel_module_files.put(file.value()));
        return Status::invalid_argument("the descriptor names another kind of module file");
    }
    return file;
}

Status native_module_file_reference(ModuleFile *file)
{
    return fs::kernel_module_files.reference(file);
}

Status native_module_file_put(ModuleFile *file)
{
    return fs::kernel_module_files.put(file);
}

// ---- Row 16 -------------------------------------------------------------------

Status native_module_sysfs_device(const NativeModuleContext &context, ModuleCharRegion *region,
                                  const ModuleSysfsDevice &device)
{
    auto owner = owner_slot(context);
    if (!owner) return owner.status();
    return fs::kernel_module_files.set_sysfs(owner.value(), region, device);
}
} // namespace ok

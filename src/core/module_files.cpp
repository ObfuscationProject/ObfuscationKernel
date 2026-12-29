// Module files (ok/core/module_files.hpp, docs/modules/module-files.md): the
// exported calls over the kernel's module file table, the calling process's
// address space and descriptor table.

#include "ok/core/module_files.hpp"

#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/user/module_mappings.hpp"
#include "ok/user/uaccess.hpp"

namespace ok
{
namespace
{
namespace hw = arch::execution;
static_assert(fs::module_slot_capacity == max_native_modules);

Result<u16> owner_slot(const NativeModuleContext& context)
{
    auto slot = native_module_loader().memory_slot(context);
    if (!slot)
    {
        return slot.status();
    }
    return static_cast<u16>(slot.value());
}

const hw::AddressSpace* space_of(const ModuleCall& call)
{
    return static_cast<const hw::AddressSpace*>(call.space);
}
} // namespace

// ---- Row 12 -------------------------------------------------------------------

Result<ModuleCharRegion*> native_module_register_chrdev(
    const NativeModuleContext& context,
    u32 major,
    u32 first_minor,
    u32 count,
    std::string_view name,
    ModuleFileOperations& operations,
    void* driver_data
)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files
        .register_region(owner.value(), major, first_minor, count, name, operations, driver_data);
}

Status native_module_unregister_chrdev(const NativeModuleContext& context, ModuleCharRegion* region)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files.unregister_region(owner.value(), region);
}

u32 native_module_chrdev_major(const ModuleCharRegion* region)
{
    auto major = fs::kernel_module_files.region_major(region);
    return major ? major.value() : 0;
}

Status native_module_chrdev_add_node(
    const NativeModuleContext& context,
    ModuleCharRegion* region,
    u32 minor,
    std::string_view path,
    u32 mode
)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files.add_node(owner.value(), region, minor, path, mode);
}

Status native_module_chrdev_remove_node(const NativeModuleContext& context, ModuleCharRegion* region, u32 minor)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files.remove_node(owner.value(), region, minor);
}

void native_module_file_wake(ModuleFile* file)
{
    auto handle = fs::kernel_module_files.handle_of(file);
    if (!handle || !module_file_binding.scheduler)
    {
        return;
    }
    if (file->major == fs::window_major && file->minor == fs::window_minor)
    {
        module_file_binding.scheduler->wake_window_file(handle.value());
        return;
    }
    module_file_binding.scheduler->wake_waiters(
        sched::ThreadWaitReason::device_read,
        fs::module_file_wait_key(handle.value())
    );
}

// ---- Row 13 -------------------------------------------------------------------

Status native_module_copy_from_user(const ModuleCall& call, void* destination, uptr source, usize size)
{
    const auto* space = space_of(call);
    if (!space)
    {
        return Status::fault("module call has no user address space");
    }
    if (size == 0)
    {
        return Status::success();
    }
    if (!destination)
    {
        return Status::invalid_argument("copy destination is null");
    }
    return user::uaccess::copy_from_user(*space, destination, source, size);
}

Status native_module_copy_to_user(const ModuleCall& call, uptr destination, const void* source, usize size)
{
    const auto* space = space_of(call);
    if (!space)
    {
        return Status::fault("module call has no user address space");
    }
    if (size == 0)
    {
        return Status::success();
    }
    if (!source)
    {
        return Status::invalid_argument("copy source is null");
    }
    return user::uaccess::copy_to_user(*space, destination, source, size);
}

namespace
{
bool scalar_size(uptr address, usize size)
{
    return (size == 1 || size == 2 || size == 4 || size == 8) && address % size == 0;
}
} // namespace

Status native_module_get_user(const ModuleCall& call, uptr source, void* value, usize size)
{
    if (!scalar_size(source, size))
    {
        return Status::invalid_argument("get_user takes an aligned 1, 2, 4 or 8 bytes");
    }
    return native_module_copy_from_user(call, value, source, size);
}

Status native_module_put_user(const ModuleCall& call, uptr destination, const void* value, usize size)
{
    if (!scalar_size(destination, size))
    {
        return Status::invalid_argument("put_user takes an aligned 1, 2, 4 or 8 bytes");
    }
    return native_module_copy_to_user(call, destination, value, size);
}

bool native_module_user_range(const ModuleCall& call, uptr address, usize size, bool write)
{
    const auto* space = space_of(call);
    return space && user::uaccess::user_range(*space, address, size, write);
}

// ---- Row 14 -------------------------------------------------------------------

Result<ModuleFile*> native_module_anon_file_create(
    const NativeModuleContext& context,
    ModuleFileOperations& operations,
    void* private_data,
    u32 flags,
    std::string_view name
)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files.create_anonymous(owner.value(), operations, private_data, flags, name);
}

Result<i32> native_module_file_install(const ModuleCall& call, ModuleFile* file, u32 fd_flags)
{
    if (!module_file_binding.posix)
    {
        return Status::not_initialized("module files are not bound");
    }
    if (fd_flags & ~0x080000U)
    {
        return Status::invalid_argument("install takes only O_CLOEXEC");
    }
    auto handle = fs::kernel_module_files.handle_of(file);
    if (!handle)
    {
        return handle.status();
    }
    if (static_cast<u32>(module_file_binding.posix->getpid()) != call.pid)
    {
        return Status::denied("install names a process other than the caller");
    }
    // The description's own reference.
    if (auto status = fs::kernel_module_files.reference(file); !status)
    {
        return status;
    }
    auto installed =
        module_file_binding.posix->install_module_file(handle.value(), file->flags, (fd_flags & 0x080000U) != 0);
    if (!installed)
    {
        static_cast<void>(fs::kernel_module_files.put(file));
        return installed.status();
    }
    return static_cast<i32>(installed.value());
}

Result<ModuleFile*> native_module_file_get(const ModuleCall& call, i32 fd, const ModuleFileOperations* expected)
{
    if (!module_file_binding.posix)
    {
        return Status::not_initialized("module files are not bound");
    }
    if (static_cast<u32>(module_file_binding.posix->getpid()) != call.pid)
    {
        return Status::denied("fget names a process other than the caller");
    }
    auto handle = module_file_binding.posix->module_file_of(fd);
    if (!handle)
    {
        return handle.status();
    }
    auto file = fs::kernel_module_files.acquire(handle.value());
    if (!file)
    {
        return file.status();
    }
    if (expected && file.value()->operations != expected)
    {
        static_cast<void>(fs::kernel_module_files.put(file.value()));
        return Status::invalid_argument("the descriptor names another kind of module file");
    }
    return file;
}

Status native_module_file_reference(ModuleFile* file)
{
    return fs::kernel_module_files.reference(file);
}

Status native_module_file_put(ModuleFile* file)
{
    return fs::kernel_module_files.put(file);
}

// ---- Row 15 -------------------------------------------------------------------

Status native_module_unmap_mapping_range(const NativeModuleContext& context, void* object, u64 first_page, u64 pages)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    if (!object)
    {
        return Status::invalid_argument("unmap_mapping_range needs an object");
    }
    if (!smp::check_class_wait("unmap_mapping_range under a spin lock"))
    {
        return Status::denied("cannot wait in this context");
    }
    // Without the native runtime no process maps anything.
    if (&user::native::zap_module_mappings == nullptr)
    {
        return Status::success();
    }
    return user::native::zap_module_mappings(object, first_page, pages);
}

// ---- Row 16 -------------------------------------------------------------------

Status native_module_sysfs_device(
    const NativeModuleContext& context,
    ModuleCharRegion* region,
    const ModuleSysfsDevice& device
)
{
    auto owner = owner_slot(context);
    if (!owner)
    {
        return owner.status();
    }
    return fs::kernel_module_files.set_sysfs(owner.value(), region, device);
}
} // namespace ok

#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_ARCH_SMP_START)
// Debug SMP boots, after bring-up (docs/modules/module-files.md, "Evidence"):
// every online CPU races over one module file table at once -- path opens of
// one node, references and puts of one shared anonymous file, anonymous files
// of its own -- and every file must be released exactly once, with no lock
// order violation (OK_SMP_MODULE_FILES). The secondaries run their share from
// their kernel loop (secondary_test_work), woken by an IPI.
#include "ok/arch/clock.hpp"
#include "ok/smp/bringup.hpp"

extern "C" void ok_platform_console_write_char(char);

namespace ok::test
{
namespace
{
struct RaceOperations final : ModuleFileOperations
{
    void release(ModuleFile&) override
    {
        releases.fetch_add(1, std::memory_order_relaxed);
    }

    std::atomic<u32> releases{0};
};

constinit fs::ModuleFileTable race_table;
RaceOperations race_operations;
constinit std::atomic<u32> race_generation{0};
constinit std::atomic<u32> race_made{0};
constinit std::atomic<u32> race_failures{0};
constinit std::array<std::atomic<u32>, smp::max_cpus> race_seen{};
constinit std::array<std::atomic<bool>, smp::max_cpus> race_done{};
ModuleFile* race_shared{};
// The first lock order violation any CPU records during the race.
constinit std::atomic<bool> race_violation_seen{false};
constinit smp::LockViolation race_violation{};

void record_violation(const smp::LockViolation& violation) noexcept
{
    if (!race_violation_seen.exchange(true, std::memory_order_acq_rel))
    {
        race_violation = violation;
    }
}

u16 race_node{};
constexpr u32 race_rounds = 400;
constexpr u16 race_owner = fs::module_slot_capacity - 1;

void race_share(u32 cpu)
{
    const ModuleCall call{nullptr, 0, cpu, 0, 0, 0, 0, 0, 0};
    for (u32 round = 0; round < race_rounds; ++round)
    {
        if (!race_table.reference(race_shared))
        {
            race_failures.fetch_add(1, std::memory_order_relaxed);
        }
        auto opened = race_table.open_node(race_node, 2, call);
        ModuleFile* own{};
        if ((round + cpu) % 2 == 0)
        {
            if (auto created = race_table.create_anonymous(race_owner, race_operations, nullptr, 2, "[race]"); created)
            {
                own = created.value();
                race_made.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!race_table.put(race_shared))
        {
            race_failures.fetch_add(1, std::memory_order_relaxed);
        }
        if (opened)
        {
            race_made.fetch_add(1, std::memory_order_relaxed);
            if (!race_table.put(opened.value()))
            {
                race_failures.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (own && !race_table.put(own))
        {
            race_failures.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void race_emit(std::string_view text)
{
    for (const char value : text)
    {
        ok_platform_console_write_char(value);
    }
}

void race_emit_number(u64 value)
{
    char digits[24];
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
    } while ((value /= 10) != 0);
    while (count)
    {
        const char one = digits[--count];
        ok_platform_console_write_char(one);
    }
}
} // namespace

bool secondary_test_work(u32 cpu)
{
    const u32 generation = race_generation.load(std::memory_order_acquire);
    if (generation == 0 || cpu >= smp::max_cpus || race_seen[cpu].load(std::memory_order_relaxed) == generation)
    {
        return false;
    }
    race_seen[cpu].store(generation, std::memory_order_relaxed);
    race_share(cpu);
    race_done[cpu].store(true, std::memory_order_release);
    return true;
}

void module_files_smp_check()
{
    bool setup = false;
    auto region = race_table.register_region(race_owner, 226, 0, 1, "race", race_operations, nullptr);
    if (region && race_table.add_node(race_owner, region.value(), 0, "race0", 0600))
    {
        if (const auto node = race_table.find_node(-1, "race0"))
        {
            if (auto shared = race_table.create_anonymous(race_owner, race_operations, nullptr, 2, "[shared]"); shared)
            {
                race_node = *node;
                race_shared = shared.value();
                setup = true;
            }
        }
    }
    const u32 online = smp::online_mask();
    u32 finished = 0;
    u64 violations_before = 0;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        violations_before += smp::lock_violation_count(cpu);
    }
    const auto previous_handler = smp::lock_violation_handler;
    smp::lock_violation_handler = record_violation;
    if (setup)
    {
        const u32 self = smp::current_cpu();
        race_generation.store(1, std::memory_order_release);
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if (cpu != self && (online & (u32{1} << cpu)) != 0)
            {
                smp::send_ipi(cpu, smp::ipi_kick);
            }
        }
        race_share(self);
        race_done[self].store(true, std::memory_order_release);
        const auto start = arch::monotonic_nanoseconds();
        for (;;)
        {
            finished = 0;
            for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
            {
                if (race_done[cpu].load(std::memory_order_acquire))
                {
                    finished |= u32{1} << cpu;
                }
            }
            if ((finished & online) == online)
            {
                break;
            }
            const auto now = arch::monotonic_nanoseconds();
            if (!start || !now || now.value() - start.value() > 5'000'000'000ULL)
            {
                break;
            }
            smp::serve_while_polling();
        }
    }
    const bool everyone = setup && (finished & online) == online;
    const bool put_shared = setup && race_table.put(race_shared).ok();
    const u32 made = race_made.load(std::memory_order_relaxed) + (setup ? 1 : 0);
    const u32 releases = race_operations.releases.load(std::memory_order_relaxed);
    const bool empty = race_table.statistics().files == 0 && race_table.files_of(race_owner) == 0;
    const bool unregistered = setup && race_table.unregister_region(race_owner, region.value()).ok();
    smp::lock_violation_handler = previous_handler;
    u64 violations = 0;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        violations += smp::lock_violation_count(cpu);
    }
    violations -= violations_before; // Recorded during the race only.
    const bool pass = everyone && put_shared && releases == made && empty && unregistered
                      && race_failures.load(std::memory_order_relaxed) == 0 && violations == 0;
    race_emit("OK_SMP_MODULE_FILES scope=hardware cpus=");
    race_emit_number(smp::cpu_count(finished & online));
    race_emit(" rounds=");
    race_emit_number(race_rounds);
    race_emit(" files=");
    race_emit_number(made);
    race_emit(" releases=");
    race_emit_number(releases);
    race_emit(" lock_violations=");
    race_emit_number(violations);
    if (race_violation_seen.load(std::memory_order_acquire))
    {
        race_emit(" violation=");
        race_emit_number(static_cast<u64>(race_violation.kind));
        race_emit(":");
        race_emit_number(static_cast<u64>(race_violation.held));
        race_emit(":");
        race_emit_number(static_cast<u64>(race_violation.wanted));
        race_emit(":cpu");
        race_emit_number(race_violation.cpu);
    }
    race_emit(" violations_before=");
    race_emit_number(violations_before);
    race_emit(pass ? " race=pass\n" : " race=fail\n");
}
} // namespace ok::test
#endif
#if defined(OK_ENABLE_TEST_POINTS) && !defined(OK_ARCH_SMP_START)
// UP profiles start no secondary: nothing to race.
namespace ok::test
{
bool secondary_test_work(u32)
{
    return false;
}

void module_files_smp_check()
{
}
} // namespace ok::test
#endif

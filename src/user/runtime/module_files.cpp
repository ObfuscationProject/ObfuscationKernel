// Module files (docs/modules/module-files.md): ioctl, read, write and poll
// on descriptors that name a native module's file, for both personalities
// (the Linux adapter forwards ioctl here and reaches read and write through
// the shared native calls). Each call pins its descriptor, takes a reference
// on the file and calls the module with no kernel lock held; the module
// serializes itself. A call's waits end when its thread must take a signal or
// exit ("Signals").
#include "ok/arch/execution_spaces.hpp"
#include "ok/core/module_services.hpp"
#include "ok/event/node.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/driver_call.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "private.hpp"

#include <optional>

// Weak: hosted runtime builds link no module services (no frame is a module
// page) and their mock backends need not model driver-backed pages; nothing is
// mapped there, so neither is reached.
namespace ok
{
Result<memory::PhysicalFrame> native_module_page_of(uptr address) __attribute__((weak));

namespace arch::execution
{
Status insert_device_page(const AddressSpace& space, const PageMapping& page) __attribute__((weak));
Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages) __attribute__((weak));
} // namespace arch::execution
} // namespace ok

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
sched::PinnedDescription module_target(Kernel& kernel, uptr fd)
{
    if (fd >= sched::max_process_fds)
    {
        return {};
    }
    // A sibling may already have replaced the routed descriptor.
    return kernel.posix().pin(static_cast<i32>(fd));
}

ModuleCall module_call(Kernel& kernel, sched::ProcessControlBlock& process, const sched::OpenFileDescription& open)
{
    const auto* thread = kernel.scheduler().current_thread();
    const auto& identity = process.credentials();
    return {
        &process.resources().native_space,
        static_cast<u32>(process.pid()),
        thread ? static_cast<u32>(thread->tid) : 0U,
        identity.uid,
        identity.gid,
        identity.euid,
        identity.egid,
        (process.resources().personality == sched::UserPersonality::linux ? u32{module_call_linux} : 0U)
            | ((open.flags & posix::o_NONBLOCK) ? u32{module_call_nonblock} : 0U),
        0
    };
}

constexpr i64 eagain = -OK_EAGAIN;
constexpr i64 eintr = -OK_EINTR;

// ---- Signals (module-files.md "Signals") ------------------------------------

// The calling thread of the module call this CPU runs. Written and read only
// by its own CPU (a call never migrates), so no lock and no atomic.
struct ModuleCallRecord
{
    const sched::ProcessControlBlock* process{};
    const sched::ThreadControlBlock* thread{};
    u64 next_check{};   // When the exact signal test may run again (0: now).
    bool interrupted{}; // Kept for the rest of the call once true.
};

constinit std::array<ModuleCallRecord, smp::max_cpus> module_calls{};
// The exact signal test takes the signal gate: at most once a millisecond.
constexpr u64 module_signal_check_ns = 1'000'000;
// A parked restart whose signal went away re-dispatches after this.
constexpr u64 module_restart_retry_ns = 1'000'000;

// Marks this CPU as running a module call for (process, thread) for the
// scope's lifetime; a null process masks an outer record (a nested call
// whose waits stay uninterruptible, such as a fault a copy asks for).
class ModuleCallScope final
{
public:
    ModuleCallScope(const sched::ProcessControlBlock* process, const sched::ThreadControlBlock* thread) noexcept
        : cpu_(smp::current_cpu())
    {
        if (cpu_ >= smp::max_cpus)
        {
            return;
        }
        saved_ = module_calls[cpu_];
        module_calls[cpu_] = {process && thread ? process : nullptr, process ? thread : nullptr, 0, false};
    }

    ~ModuleCallScope()
    {
        if (cpu_ < smp::max_cpus)
        {
            module_calls[cpu_] = saved_;
        }
    }

    ModuleCallScope(const ModuleCallScope&) = delete;
    ModuleCallScope& operator=(const ModuleCallScope&) = delete;

    // Whether a wait of this call was interrupted.
    [[nodiscard]] bool interrupted() const noexcept
    {
        return cpu_ < smp::max_cpus && module_calls[cpu_].interrupted;
    }

private:
    smp::CpuId cpu_;
    ModuleCallRecord saved_{};
};

// A notification can beat installation of the retry timer.
bool arm_module_retry(
    sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    sched::WaitTicket ticket,
    u64 key,
    u64 now
)
{
    return scheduler.arm_wait_deadline(ticket, now + module_restart_retry_ns, sched::DeadlineAction::retry)
           || scheduler.observe_wait(process, thread, ticket, sched::ThreadWaitReason::device_read, key)
                  == sched::WaitCompletion::ready;
}

// A module call returned -ERESTARTSYS: EINTR, or a park whose resume restarts
// the call under SA_RESTART or makes it EINTR (the module call signal family,
// jobctl.cpp). A Linux call with a captured origin binds its park; a pending
// exit, the native personality or a refused binding gets EINTR.
i64 restart_module_call(Kernel& kernel, sched::ProcessControlBlock& process, i32 fd, u64 key, bool& complete)
{
    auto& scheduler = kernel.scheduler();
    auto* thread = scheduler.current_thread();
    if (!thread || thread->owner != process.pid() || scheduler.exit_pending(process.pid())
        || scheduler.frozen(process.pid()) || process.resources().personality != sched::UserPersonality::linux)
    {
        return eintr;
    }
    // A sibling's mmap moves the captured origin holding mm; this call may run
    // without the kernel lock.
    const sched::AddressSpaceGate::Hold space(process.resources().vm().mm);
    const auto origin = syscall_origins.identity(process, *thread);
    const auto now = arch::monotonic_nanoseconds();
    if (!origin.capture || !now)
    {
        return eintr;
    }
    auto ticket = scheduler.register_current_wait(sched::ThreadWaitReason::device_read, key);
    if (!ticket)
    {
        return eintr;
    }
    if (!syscall_origins.bind_module_call(origin, thread->native_frame, {ticket.value(), fd, key})
        || !arm_module_retry(scheduler, process, *thread, ticket.value(), key, now.value()))
    {
        static_cast<void>(scheduler.complete_wait(ticket.value(), sched::WaitCompletion::cancelled));
        return eintr;
    }
    complete = false; // The resume decides; a completed retry re-dispatches the call.
    return eagain;
}

// The wait that the answer of a file's service names, if it lets the call sleep.
std::optional<u32> parked_on(i64 result)
{
    return result <= ModuleCallParking::parks && result > ModuleCallParking::parks - i64{ModuleCallParking::waits}
               ? std::optional{static_cast<u32>(ModuleCallParking::parks - result)}
               : std::nullopt;
}

// The service of the file is not done with the call. The thread sleeps until the service wakes it,
// and looks again after a while in case of a signal.
i64 park_module_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ModuleFileHandle file,
    i32 fd,
    u32 wait,
    bool& complete,
    bool resumes_file = true
)
{
    constexpr u64 patience = 20'000'000;
    auto& scheduler = kernel.scheduler();
    auto* thread = scheduler.current_thread();
    const auto now = arch::monotonic_nanoseconds();
    const u64 key = ModuleCallParking::key | wait;
    auto ticket = thread && now ? scheduler.register_current_wait(sched::ThreadWaitReason::device_read, key)
                                : Status::fault("no thread to park");
    if (!ticket)
    {
        return eintr;
    }
    bind_module_wait(process, *thread, file, fd, ticket.value(), key);
    if (!resumes_file)
    {
        // The call is no file call, so it comes back on its own route and looks its file up again.
        thread->module_read = {};
    }
    if (!scheduler.arm_wait_deadline(ticket.value(), now.value() + patience, sched::DeadlineAction::retry)
        && scheduler.wait_pending(ticket.value()))
    {
        scheduler.cancel_current_wait(ticket.value());
        return eintr;
    }
    if (module_call_parking.due(wait))
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, key);
    }
    complete = false;
    return eagain;
}
} // namespace

// ---- Row 15: driver-backed user mappings ----------------------------------

constinit ModuleMappings module_mappings{};

void* RuntimeMappingBackend::allocate_page()
{
    auto run = page_pool.allocate_object_run(1, hw::page_size, false);
    return run ? reinterpret_cast<void*>(run.value()) : nullptr;
}

void RuntimeMappingBackend::release_page(void* page)
{
    static_cast<void>(page_pool.release_object_run(reinterpret_cast<uptr>(page), 1));
}

uptr RuntimeMappingBackend::clear(const void* owner, uptr address, usize pages)
{
    const auto& resources = *static_cast<const sched::ProcessResources*>(owner);
    const auto space = sched::read_native_space(resources);
    if (&hw::clear_device_pages == nullptr)
    {
        return 0;
    }
    static_cast<void>(hw::clear_device_pages(space, address, pages));
    return space.root;
}

Status RuntimeMappingBackend::insert(const void* owner, const hw::PageMapping& page)
{
    const auto& resources = *static_cast<const sched::ProcessResources*>(owner);
    if (&hw::insert_device_page == nullptr)
    {
        return Status::unsupported("this backend maps no driver-backed page");
    }
    return hw::insert_device_page(resources.native_space, page);
}

void RuntimeMappingBackend::quiesce(uptr root)
{
    static_cast<void>(smp::quiesce_root(root));
}

Status RuntimeMappingBackend::reference(ModuleFile* file)
{
    return fs::kernel_module_files.reference(file);
}

Status RuntimeMappingBackend::put(ModuleFile* file)
{
    return fs::kernel_module_files.put(file);
}

Status remove_module_range(sched::ProcessResources& resources, uptr begin, uptr end)
{
    return module_mappings.drain([&](ModuleMappings::Pending& pending, usize& cursor)
                                 { return module_mappings.remove(&resources, begin, end, pending, cursor); });
}

namespace
{
// A module page frame (row 2): the kernel addresses it like a record's
// frame on every profile. Device memory (a BAR aperture) is not accepted yet.
bool module_page_frame(const memory::PhysicalFrame& frame)
{
    if (&native_module_page_of == nullptr || !frame.address || (frame.address & (hw::page_size - 1)))
    {
        return false;
    }
    const auto found = native_module_page_of(frame.address);
    return found && found.value().address == frame.address;
}

enum class PageFault : u8
{
    none,
    present,
    installed,
    refused,
    not_permitted,
};

// Finish outside both mm holds, including on a refusal or retry.
struct FaultPin
{
    const user::ModuleFaultTicket& ticket;

    ~FaultPin()
    {
        if (auto status = module_mappings.finish(ticket); !status)
        {
            runtime_failure = status;
        }
    }
};

// One page of a module file mapping: prepare under mm, the module's fault
// with no lock, commit under mm; a commit that finds the area changed or
// zapped asks again. `present` when the page already had a translation.
PageFault module_page_fault(sched::ProcessResources& resources, uptr address)
{
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        std::optional<user::ModuleFaultTicket> ticket;
        bool present = false;
        {
            const sched::AddressSpaceGate::Hold hold(resources.mm);
            if (resources.mm.dead)
            {
                return PageFault::none;
            }
            ticket = module_mappings.prepare(&resources, address);
            if (!ticket)
            {
                return PageFault::none;
            }
            present = hw::user_range(resources.native_space, ticket->address, 1, false);
        }
        // A fault's waits stay uninterruptible, even under a read's record.
        const ModuleCallScope masked{nullptr, nullptr};
        const FaultPin pin{*ticket};
        if (present || !ticket->flags)
        {
            return present ? PageFault::present : PageFault::not_permitted;
        }
        ModuleFault answer{};
        const i64 status = ticket->file->operations->fault(*ticket->file, ticket->object, ticket->page, answer);
        auto committed = user::ModuleCommit::failed;
        if (status >= 0 && module_page_frame(answer.frame))
        {
            const sched::AddressSpaceGate::Hold hold(resources.mm);
            if (!resources.mm.dead)
            {
                if (ticket->flags & hw::page_execute)
                {
                    hw::prepare_device_code(resources.native_space);
                }
                committed = module_mappings.commit(
                    *ticket,
                    {0, answer.frame.address, 0, 0, hw::device_page_attribute(static_cast<u8>(answer.attribute))}
                );
                if (committed == user::ModuleCommit::installed)
                {
                    resources.mm.translations_changed();
                }
            }
        }
        if (committed == user::ModuleCommit::installed)
        {
            return PageFault::installed;
        }
        if (committed == user::ModuleCommit::failed)
        {
            return PageFault::refused;
        }
    }
    // Raced by zaps every time: the access repeats and faults again.
    return PageFault::installed;
}
} // namespace

ModuleFaultResult resolve_module_fault(sched::ProcessResources& caller, uptr address, u32 translations)
{
    auto& resources = caller.vm();
    if (!smp::check_class_wait(__func__))
    {
        return ModuleFaultResult::bus_error;
    }
    switch (module_page_fault(resources, address))
    {
        case PageFault::none:
            return ModuleFaultResult::none;
        case PageFault::installed:
            return ModuleFaultResult::resolved;
        case PageFault::refused:
            return ModuleFaultResult::bus_error;
        case PageFault::not_permitted:
            return ModuleFaultResult::segmentation;
        case PageFault::present:
            // Another thread installed it after this entry began (resume), or the
            // access needs more than the mapping permits.
            return resources.mm.translation_sequence.load(std::memory_order_acquire) != translations
                       ? ModuleFaultResult::resolved
                       : ModuleFaultResult::segmentation;
    }
    return ModuleFaultResult::segmentation;
}

usize populate_module_pages(sched::ProcessResources& resources, uptr address, usize size)
{
    if (!size || address < hw::user_begin || address >= hw::user_end || size > hw::user_end - address)
    {
        return 0;
    }
    if (!module_mappings.occupied(&resources, address, address + size))
    {
        return 0;
    }
    usize installed = 0;
    for (uptr page = address & ~uptr{hw::page_size - 1}; page < address + size; page += hw::page_size)
    {
        const auto result = module_page_fault(resources, page);
        if (result == PageFault::installed)
        {
            ++installed;
        }
        else if (result == PageFault::refused || result == PageFault::not_permitted)
        {
            break;
        }
    }
    return installed;
}

void bind_module_wait(
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::ModuleFileHandle file,
    i32 fd,
    sched::WaitTicket ticket,
    u64 key
)
{
    thread.module_read = file;
    thread.module_fd = fd;
    // A Linux call binds each wait of its re-dispatched call, so a caught signal
    // interrupts or restarts it (module-files.md).
    if (process.resources().personality != sched::UserPersonality::linux)
    {
        return;
    }
    const sched::AddressSpaceGate::Hold space(process.resources().vm().mm);
    const auto origin = syscall_origins.identity(process, thread);
    if (origin.capture && !syscall_origins.bind_module_call(origin, thread.native_frame, {ticket, fd, key}))
    {
        syscall_origins.revoke(thread);
    }
}

bool module_file_ioctl(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool& complete,
    i64& result
)
{
    auto target = module_target(kernel, a[0]);
    if (!target || !target->module_file)
    {
        return false;
    }
    auto file = fs::kernel_module_files.acquire(target->module_file);
    if (!file)
    {
        result = -OK_EBADF;
        return true;
    }
    const auto call = module_call(kernel, process, *target.get());
    {
        const ModuleCallScope scope{&process, kernel.scheduler().current_thread()};
        const smp::DriverCallWindow unlocked;
        const auto command = static_cast<u32>(a[1]);
        result = event::hooks.operations && file.value()->operations == event::hooks.operations
                     ? event::hooks.control(
                           kernel,
                           process,
                           call,
                           *file.value(),
                           target->module_file,
                           static_cast<i32>(a[0]),
                           command,
                           a[2],
                           complete
                       )
                     : file.value()->operations->ioctl(*file.value(), call, command, a[2]);
    }
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    if (const auto wait = parked_on(result))
    {
        result = park_module_call(kernel, process, target->module_file, static_cast<i32>(a[0]), *wait, complete);
    }
    else if (result == module_restart_syscall)
    {
        result = restart_module_call(
            kernel,
            process,
            static_cast<i32>(a[0]),
            fs::module_file_wait_key(target->module_file),
            complete
        );
    }
    return true;
}

i64 module_file_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool writing,
    bool& complete,
    const sched::OpenFileDescription& target,
    bool positioned
)
{
    const PipeVector vector{a[1], a[2]};
    return module_file_vector_io(
        kernel,
        process,
        static_cast<i32>(a[0]),
        {&vector, 1},
        writing,
        complete,
        target,
        positioned ? std::optional<u64>{a[3]} : std::nullopt
    );
}

// read, write, pread64, pwrite64, readv and writev (module-files.md). Each
// segment is one call of the module's read or write, as Linux's
// do_loop_readv_writev; the position starts at the pread/pwrite offset (0
// for the stream calls) and advances by what the module transferred. A
// blocking read can park until the first byte moves, even after empty vectors.
i64 module_file_vector_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    i32 fd,
    std::span<const PipeVector> vectors,
    bool writing,
    bool& complete,
    const sched::OpenFileDescription& target,
    std::optional<u64> offset
)
{
    i64 result{};
    if (!target.module_file || (writing ? !target.writable : !target.readable))
    {
        return -OK_EBADF;
    }
    auto file = fs::kernel_module_files.acquire(target.module_file);
    if (!file)
    {
        return -OK_EBADF;
    }
    const auto call = module_call(kernel, process, target);
    auto* const caller = kernel.scheduler().current_thread();
    const ModuleCallScope scope{&process, caller};
    const u64 key = fs::module_file_wait_key(target.module_file);
    const bool park = !writing && !(target.flags & posix::o_NONBLOCK);
    u64 position = offset ? *offset : 0;
    auto& operations = *file.value()->operations;
    const auto transfer = [&](const PipeVector& vector)
    {
        u64 at = position;
        const smp::DriverCallWindow unlocked;
        const i64 moved = writing ? operations.write(*file.value(), call, vector.base, vector.length, at)
                                  : operations.read(*file.value(), call, vector.base, vector.length, at);
        return moved;
    };
    i64 total = 0;
    result = 0;
    for (usize index = 0; index < vectors.size(); ++index)
    {
        if (!vectors[index].length && vectors.size() > 1)
        {
            continue;
        }
        i64 moved = transfer(vectors[index]);
        if (!total && park && moved == eagain)
        {
            // Link the wait, then ask again: a wake between the module's first
            // -EAGAIN and the link is seen by the second read (spec 4.3 A3).
            auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::device_read, key);
            if (!ticket)
            {
                moved = error(ticket.status());
            }
            else if ((moved = transfer(vectors[index])) == eagain)
            {
                // Link before testing for a close, bypassing the syscall binding.
                const auto current = kernel.scheduler().pin_descriptor(process.resources(), fd, true);
                if (!caller || !current || current->module_file != target.module_file)
                {
                    kernel.scheduler().cancel_current_wait(ticket.value());
                    static_cast<void>(fs::kernel_module_files.put(file.value()));
                    return -OK_EBADF;
                }
                bind_module_wait(process, *caller, target.module_file, fd, ticket.value(), key);
                complete = false; // The re-dispatched call replaces it.
                result = eagain;
                static_cast<void>(fs::kernel_module_files.put(file.value()));
                return result;
            }
            else
            {
                kernel.scheduler().cancel_current_wait(ticket.value());
            }
        }
        if (moved < 0)
        {
            // Bytes that moved are the result; a restart repeats the whole call.
            if (total)
            {
                result = total;
            }
            else if (moved == module_restart_syscall)
            {
                result = restart_module_call(kernel, process, static_cast<i32>(fd), key, complete);
            }
            else
            {
                result = moved;
            }
            break;
        }
        total += moved;
        position += static_cast<u64>(moved);
        result = total;
        if (static_cast<usize>(moved) < vectors[index].length)
        {
            break;
        }
    }
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    return result;
}

// mmap of a module file (row 15): MAP_SHARED only; the module validates the
// request with no lock held, then the kernel places an area that shows the
// module's object and owns a file reference. No page is mapped until touched.
bool module_file_mmap(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& target,
    const std::array<uptr, 6>& a,
    bool& complete,
    i64& result
)
{
    if (a[3] & posix::map_ANONYMOUS)
    {
        return false;
    }
    if (!target || !target->module_file)
    {
        return false;
    }
    const bool exclusive = process.resources().personality == Personality::linux && (a[3] & linux_map_fixed_noreplace);
    const auto mode = exclusive ? (a[3] & ~linux_map_fixed_noreplace) | posix::map_FIXED : a[3];
    // Private (copy-on-write) mappings of module objects are refused.
    if (!(mode & posix::map_SHARED) || (mode & ~uptr(posix::map_SHARED | posix::map_FIXED)) || !a[1]
        || (a[5] & (hw::page_size - 1)) || a[1] > hw::user_end - hw::user_begin)
    {
        result = -OK_EINVAL;
        return true;
    }
    const uptr protection = a[2];
    if (!target->readable || ((protection & posix::prot_WRITE) && !target->writable))
    {
        result = -OK_EACCES;
        return true;
    }
    constexpr uptr linux_prot_exec = 0x4;
    const bool executable =
        (protection & linux_prot_exec) && process.resources().personality == sched::UserPersonality::linux;
    if ((protection & ~uptr(posix::prot_READ | posix::prot_WRITE | linux_prot_exec))
        || ((protection & linux_prot_exec) && !executable) || (executable && (protection & posix::prot_WRITE)))
    {
        result = -OK_EINVAL;
        return true;
    }
    u8 flags = protection ? u8{hw::page_read} : u8{0};
    if (protection & posix::prot_WRITE)
    {
        flags |= hw::page_write;
    }
    if (executable)
    {
        flags |= hw::page_execute;
    }
    auto file = fs::kernel_module_files.acquire(target->module_file);
    if (!file)
    {
        result = -OK_EBADF;
        return true;
    }
    const usize size = (a[1] + hw::page_size - 1) & ~uptr{hw::page_size - 1};
    const auto call = module_call(kernel, process, *target.get());
    const ModuleMapRequest request{a[5], size, static_cast<u32>(protection), static_cast<u32>(mode)};
    ModuleMapping mapping{};
    {
        const smp::DriverCallWindow unlocked;
        result = file.value()->operations->mmap(*file.value(), call, request, mapping);
    }
    if (result < 0)
    {
        static_cast<void>(fs::kernel_module_files.put(file.value()));
        if (result == module_restart_syscall)
        {
            result = eintr;
        }
        else if (const auto wait = parked_on(result))
        {
            result =
                park_module_call(kernel, process, target->module_file, static_cast<i32>(a[4]), *wait, complete, false);
        }
        return true;
    }
    // The area owns this reference from here; a failure closes the mapping
    // the module granted.
    auto placed = native_mmap_module(
        process.resources(),
        a[0],
        size,
        (a[3] & posix::map_FIXED) != 0,
        file.value(),
        mapping.object,
        mapping.first_page,
        flags,
        mapping.read_only,
        call.euid,
        mapping.service_picture,
        exclusive
    );
    if (!placed)
    {
        file.value()->operations->map_close(*file.value(), mapping.object);
        static_cast<void>(fs::kernel_module_files.put(file.value()));
        result = error(placed.status());
        return true;
    }
    result = static_cast<i64>(placed.value());
    return true;
}

u64 module_file_wait_key(sched::ModuleFileHandle handle)
{
    return handle ? fs::module_file_wait_key(handle) : 0;
}

bool module_file_poll_events(Kernel& kernel, sched::ProcessId pid, sched::ModuleFileHandle handle, u16& events)
{
    if (!handle)
    {
        return false;
    }
    auto file = fs::kernel_module_files.acquire(handle);
    if (!file)
    {
        events = OK_POLLERR | OK_POLLHUP;
        return true;
    }
    // A rescan can run on behalf of a different task.
    ModuleCall identity{};
    const auto major = file.value()->major;
    if ((major == fs::window_major && file.value()->minor == fs::window_minor) || major == fs::audio_major)
    {
        if (const auto* owner = kernel.scheduler().find(pid))
        {
            identity.space = &owner->resources().native_space;
            identity.pid = static_cast<u32>(pid);
            identity.euid = owner->credentials().euid;
        }
    }
    const u32 mask = file.value()->operations->poll(*file.value(), identity.pid ? &identity : nullptr);
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    events = static_cast<u16>(mask & (OK_POLLIN | OK_POLLOUT | OK_POLLERR | OK_POLLHUP | module_poll_pri));
    return true;
}
} // namespace runtime_detail
} // namespace ok::user::native

// The definition of the weak zap hook (ok/user/module_mappings.hpp), qualified
// so it is the function the header declares.
ok::Status ok::user::native::zap_module_mappings(const void* object, u64 first_page, u64 pages)
{
    auto zapped = module_mappings.zap(object, first_page, pages);
    return zapped ? Status::success() : zapped.status();
}

ok::Status ok::user::native::zap_module_file_mappings(const ModuleFile* file)
{
    auto zapped = module_mappings.zap_file(file);
    return zapped ? Status::success() : zapped.status();
}

// The kernel task platform's question on every pass of an interruptible wait
// outside a task (ok/sched/kernel_task_loop.hpp; module-files.md "Signals"):
// the calling thread of this CPU's module call has a pending exit or group
// transition (every personality) or, in a Linux process, a pending signal it
// does not block whose action interrupts a wait. The lock-free hint is read
// on every pass; the exact test takes the signal gate only by try_enter (a
// wait never blocks on the gate) and at most once a millisecond. A true
// answer is kept for the rest of the call.
bool ok::sched::module_call_interrupted() noexcept
{
    using namespace ok::user::native;
    const auto cpu = smp::current_cpu();
    if (cpu >= smp::max_cpus)
    {
        return false;
    }
    auto& record = module_calls[cpu];
    if (!record.process || !record.thread || !runtime_kernel)
    {
        return false;
    }
    if (record.interrupted)
    {
        return true;
    }
    auto& scheduler = runtime_kernel->scheduler();
    const auto pid = record.process->pid();
    if (scheduler.exit_pending(pid) || scheduler.frozen(pid))
    {
        return record.interrupted = true;
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (record.process->resources().personality != sched::UserPersonality::linux
        || !private_signal_maybe_pending(*runtime_kernel, *record.process, *record.thread))
    {
        return false;
    }
    const auto now = arch::monotonic_nanoseconds();
    const u64 at = now ? now.value() : 0;
    if (record.next_check && at < record.next_check)
    {
        return false;
    }
    const bool owned = signal_gate.owned_by_current_cpu();
    if (!owned && !signal_gate.try_enter())
    {
        return false; // Busy: the next pass asks again.
    }
    u32 signal{};
    sched::SignalAction action{};
    const bool interrupting =
        private_signal_interrupting(*runtime_kernel, *record.process, *record.thread, signal, action);
    if (!owned)
    {
        signal_gate.leave();
    }
    record.next_check = at + module_signal_check_ns;
    return record.interrupted = interrupting;
#else
    return false;
#endif
}

#ifdef OK_ENABLE_TEST_POINTS
// Debug kernels, at runtime start (the page pool and address spaces exist, no
// user process runs yet): driver-backed user mappings from a real module image
// in this guest (module-files.md "Evidence"). The files fixture module maps a
// two-page buffer object; two test processes with real address spaces mmap
// it, fault pages in (the module answers with no lock held), read and write
// them through the backend's translations with kernel user copies (a copy of
// an untouched page asks the module), get a fork copy, lose every
// translation when the module moves the buffer (unmap_mapping_range from
// module code) and fault the new contents back, take mprotect, munmap and
// exit, and the module's map_close runs once per mapping. scope=hardware for
// the backend's tables and caches and the kernel's copies through them; a user
// access by user code is the ObfuscationOS gate's.
#include "../../../tests/kernel/modules/files_fixture.hpp"
#include "ok/core/module_loader.hpp"

extern "C" const std::byte ok_module_fixture_files_begin[], ok_module_fixture_files_end[];

namespace ok::user::native
{
inline namespace runtime_detail
{
Status check_module_user_mappings(Kernel& kernel)
{
    using namespace test::files_fixture;
    auto& loader = native_module_loader();
    auto& scheduler = kernel.scheduler();
    if (!loader.bound())
    {
        return Status::not_initialized("module loader is not bound");
    }
    const std::span<const std::byte> image{
        ok_module_fixture_files_begin,
        static_cast<usize>(ok_module_fixture_files_end - ok_module_fixture_files_begin)
    };
    if (image.size() < 64)
    {
        return Status::not_found("files fixture module image is not embedded");
    }
    const auto violations = []
    {
        u64 total = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            total += smp::lock_violation_count(cpu);
        }
        return total;
    };
    const u64 violations_before = violations();
    const usize users_before = page_pool.user_count();
    const usize frames_before = kernel.memory().frames().free_frames();
    // The fixed slot table of the SMP backends is allocated by the first
    // space and kept (execution_spaces.hpp): the backend's table pages are
    // accounted apart.
    const usize tables_before = hw::ownership_report().table_pages;
    auto* const previous_kernel = runtime_kernel;
    runtime_kernel = &kernel; // uaccess recovery finds the test processes' spaces.
    const auto restore = [&](Status status)
    {
        runtime_kernel = previous_kernel;
        return status;
    };
    if (auto loaded = loader.load(image); !loaded)
    {
        return restore(loaded.status());
    }
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return restore(reference.status());
    }
    auto* device = static_cast<FilesFixtureDevice*>(reference.value().object);
    auto buffer = device->make_buffer(0x40);
    if (!buffer)
    {
        return restore(buffer.status());
    }
    ModuleFile* const file = buffer.value();

    // Two processes with an address space each (one anonymous page).
    sched::ProcessControlBlock* processes[2]{};
    for (auto& process : processes)
    {
        auto made = scheduler.create_process("module-mappings-check", {});
        if (!made)
        {
            return restore(made.status());
        }
        process = scheduler.find(made.value());
        // A first space, as an image install gives one: one private page.
        auto& resources = process->resources();
        Pages pages;
        if (auto status = allocate(pages, hw::user_begin, hw::page_read | hw::page_write); !status)
        {
            return restore(status);
        }
        auto space = create_page_space(pages);
        if (!space)
        {
            return restore(space.status());
        }
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        sched::publish_native_space(resources, space.value());
        resources.native_pages = std::move(pages);
    }
    auto& parent = processes[0]->resources();
    auto& child = processes[1]->resources();
    const auto space_of = [](sched::ProcessResources& resources) { return sched::read_native_space(resources); };
    const auto read_byte = [&](sched::ProcessResources& resources, uptr address, u8& value)
    { return uaccess::copy_from_user(space_of(resources), &value, address, 1).ok(); };

    // mmap as module_file_mmap does it: the module validates, the area takes
    // a file reference. A request past the object is the module's refusal.
    const ModuleCall call{&parent.native_space, static_cast<u32>(processes[0]->pid()), 0, 0, 0, 0, 0, 0, 0};
    ModuleMapping mapping{};
    const bool refused = file->operations->mmap(
                             *file,
                             call,
                             {buffer_offset + 2 * hw::page_size, hw::page_size, posix::prot_READ, posix::map_SHARED},
                             mapping
                         )
                         == -22;
    const i64 granted = file->operations->mmap(
        *file,
        call,
        {buffer_offset, 2 * hw::page_size, posix::prot_READ | posix::prot_WRITE, posix::map_SHARED},
        mapping
    );
    if (granted < 0)
    {
        return restore(Status::fault("the fixture refused the buffer mapping"));
    }
    if (auto status = fs::kernel_module_files.reference(file); !status)
    {
        return restore(status);
    }
    auto placed = native_mmap_module(
        parent,
        0,
        2 * hw::page_size,
        false,
        file,
        mapping.object,
        mapping.first_page,
        hw::page_read | hw::page_write
    );
    if (!placed)
    {
        file->operations->map_close(*file, mapping.object);
        static_cast<void>(fs::kernel_module_files.put(file));
        return restore(placed.status());
    }
    const uptr address = placed.value();

    // Nothing is translated until touched; a user fault asks the module.
    const bool lazy = !hw::user_range(space_of(parent), address, 1);
    const bool faulted =
        resolve_module_fault(parent, address + 5, parent.mm.translation_sequence.load()) == ModuleFaultResult::resolved
        && hw::user_range(space_of(parent), address, hw::page_size, true);
    u8 value{};
    const bool copied = read_byte(parent, address + 5, value) && value == 0x40;
    // A kernel copy into the untouched second page: the recovery asks the
    // module, and the write lands in the module's page.
    const u8 written = 0x99;
    const bool populated = uaccess::copy_to_user(space_of(parent), address + hw::page_size + 7, &written, 1).ok()
                           && device->buffer_byte(1, 7) == 0x99;

    // fork: the child's copy (map_open), faulted on its own.
    const bool forked =
        module_mappings
            .drain([&](ModuleMappings::Pending& pending, usize& cursor)
                   { return module_mappings.copy(&parent, &child, pending, cursor); })
            .ok()
        && device->map_counts().opens == 1 && !hw::user_range(space_of(child), address, 1)
        && resolve_module_fault(child, address, child.mm.translation_sequence.load()) == ModuleFaultResult::resolved
        && read_byte(child, address, value) && value == 0x40;

    // The module moves the buffer: every translation goes in both processes
    // before unmap_mapping_range returns; the next accesses fault the new
    // contents back.
    const bool zapped = device->move_buffer(0x60).ok() && !hw::user_range(space_of(parent), address, 1)
                        && !hw::user_range(space_of(parent), address + hw::page_size, 1)
                        && !hw::user_range(space_of(child), address, 1);
    const bool refaulted = read_byte(parent, address + hw::page_size + 7, value) && value == 0x61
                           && read_byte(child, address + 9, value) && value == 0x60;

    // mprotect to read-only: translations go; a fault installs read-only, and
    // a write fault on it is not permitted.
    bool protected_ok = native_mprotect(parent, address, 2 * hw::page_size, posix::prot_READ).ok()
                        && !hw::user_range(space_of(parent), address, 1);
    const u32 sequence = parent.mm.translation_sequence.load();
    protected_ok = protected_ok && resolve_module_fault(parent, address, sequence) == ModuleFaultResult::resolved
                   && hw::user_range(space_of(parent), address, 1, false)
                   && !hw::user_range(space_of(parent), address, 1, true);
    const u32 after = parent.mm.translation_sequence.load();
    protected_ok = protected_ok && resolve_module_fault(parent, address, after) == ModuleFaultResult::segmentation;
    // A cut of the mapping by mprotect is refused.
    protected_ok =
        protected_ok
        && native_mprotect(parent, address, hw::page_size, posix::prot_READ).code() == StatusCode::invalid_argument;

    // munmap of the first page trims the parent's area (no close); exit of
    // both closes the rest, once per mapping.
    const bool unmapped =
        native_munmap(parent, address, hw::page_size).ok() && module_mappings.areas_of(&parent) == 1
        && device->map_counts().closes == 0 && !hw::user_range(space_of(parent), address, 1)
        && resolve_module_fault(parent, address, parent.mm.translation_sequence.load()) == ModuleFaultResult::none;
    const auto faults = device->map_counts().faults;
    for (auto* process : processes)
    {
        release_process_memory(*process);
    }
    const auto counts = device->map_counts();
    const bool closed = counts.closes == 2 && counts.opens == 1 && counts.mmaps == 2 && counts.refused == 1
                        && module_mappings.areas_of(&parent) == 0 && module_mappings.areas_of(&child) == 0;
    for (auto* process : processes)
    {
        if (auto status = scheduler.kill_process(process->pid()); !status)
        {
            return restore(status);
        }
    }
    if (auto status = device->drop_anon(file); !status)
    {
        return restore(status);
    }
    if (auto status = device->drop_buffer(); !status)
    {
        return restore(status);
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return restore(status);
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return restore(status);
    }
    runtime_kernel = previous_kernel;
    const usize frames_after = kernel.memory().frames().free_frames();
    const usize tables_after = hw::ownership_report().table_pages;
    const bool balanced = page_pool.user_count() == users_before && tables_after >= tables_before
                          && frames_after + (tables_after - tables_before) == frames_before;
    const bool pass = refused && lazy && faulted && copied && populated && forked && zapped && refaulted && protected_ok
                      && unmapped && closed;
    const auto pass_fail = [](bool ok) { return ok ? "pass" : "fail"; };
    emit("OK_MODULE_USER_MAPPINGS scope=hardware lazy=");
    emit(pass_fail(lazy));
    emit(" fault=");
    emit(pass_fail(faulted));
    emit(" copy=");
    emit(pass_fail(copied));
    emit(" populate=");
    emit(pass_fail(populated));
    emit(" fork=");
    emit(pass_fail(forked));
    emit(" zap=");
    emit(pass_fail(zapped));
    emit(" refault=");
    emit(pass_fail(refaulted));
    emit(" protect=");
    emit(pass_fail(protected_ok));
    emit(" munmap=");
    emit(pass_fail(unmapped));
    emit(" close=");
    emit(pass_fail(closed));
    emit(" faults=");
    emit_number(faults);
    emit(" closes=");
    emit_number(counts.closes);
    emit(" lock_violations=");
    emit_number(violations() - violations_before);
    emit(" frames=");
    emit(balanced ? "balanced" : "leaked");
    if (!balanced)
    {
        emit(" free_before=");
        emit_number(frames_before);
        emit(" free_after=");
        emit_number(frames_after);
        emit(" table_pages_before=");
        emit_number(tables_before);
        emit(" table_pages_after=");
        emit_number(tables_after);
    }
    emit(" result=");
    emit(pass && balanced ? "pass" : "fail");
    emit("\n");
    return pass && balanced ? Status::success() : Status::fault("driver-backed user mapping check failed");
}

// Debug kernels, at runtime start: signals ending a module call's waits
// (module-files.md "Signals") on this profile's task platform. The files
// fixture's interruptible completion wait runs inside a module call record
// for a test process, as module_file_ioctl runs it: a completion a module
// task gives after 20 ms ends it (the wait drives the task CPU), a pending
// exit of the process ends it at once with -ERESTARTSYS and consumes nothing,
// an uninterruptible wait ignores the exit and times out, and outside a call
// the platform reports nothing. scope=hardware for the drive loop, the task
// switch, the timer and the clock; a user process taking a signal is the
// ObfuscationOS userland gate's.
Status check_module_call_signals(Kernel& kernel)
{
    using namespace test::files_fixture;
    auto& loader = native_module_loader();
    auto& scheduler = kernel.scheduler();
    if (!loader.bound())
    {
        return Status::not_initialized("module loader is not bound");
    }
    const std::span<const std::byte> image{
        ok_module_fixture_files_begin,
        static_cast<usize>(ok_module_fixture_files_end - ok_module_fixture_files_begin)
    };
    if (image.size() < 64)
    {
        return Status::not_found("files fixture module image is not embedded");
    }
    if (auto status = arch::initialize_clock(); !status.ok())
    {
        return status;
    }
    const auto violations = []
    {
        u64 total = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            total += smp::lock_violation_count(cpu);
        }
        return total;
    };
    const auto now = []
    {
        const auto value = arch::monotonic_nanoseconds();
        return value ? value.value() : 0;
    };
    const u64 violations_before = violations();
    auto* const previous_kernel = runtime_kernel;
    runtime_kernel = &kernel; // The platform's question reads the scheduler.
    const auto restore = [&](Status status)
    {
        runtime_kernel = previous_kernel;
        return status;
    };
    if (auto loaded = loader.load(image); !loaded)
    {
        return restore(loaded.status());
    }
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return restore(reference.status());
    }
    auto* device = static_cast<FilesFixtureDevice*>(reference.value().object);
    auto made_file = device->make_anon();
    if (!made_file)
    {
        return restore(made_file.status());
    }
    ModuleFile* const file = made_file.value();
    auto made = scheduler.create_process("module-signals-check", {});
    if (!made)
    {
        return restore(made.status());
    }
    auto* process = scheduler.find(made.value());
    const auto* thread = &process->leader();
    const ModuleCall call{nullptr, static_cast<u32>(process->pid()), static_cast<u32>(thread->tid), 0, 0, 0, 0, 0, 0};
    const auto ioctl = [&](u32 request, uptr milliseconds, u64& elapsed)
    {
        const u64 start = now();
        const ModuleCallScope scope{process, thread};
        const i64 result = file->operations->ioctl(*file, call, request, milliseconds);
        elapsed = now() - start;
        return result;
    };
    constexpr u64 ms = 1'000'000;
    u64 elapsed{};
    // A completion the module's task gives: the interruptible wait drives it.
    bool completed = device->arm_done(20).ok();
    completed = completed && ioctl(wait_done, 5000, elapsed) == 0 && elapsed >= 15 * ms;
    const u64 completed_ms = elapsed / ms;
    // A pending exit (a fatal signal): the wait ends at once, consuming nothing.
    static_cast<void>(scheduler.request_group_exit(process->pid(), {0, 9}));
    const u32 interrupted_before = device->interrupted_waits();
    const bool interrupted = ioctl(wait_done, 5000, elapsed) == module_restart_syscall && elapsed < 1000 * ms
                             && device->interrupted_waits() == interrupted_before + 1;
    const u64 interrupted_ms = elapsed / ms;
    // An uninterruptible wait ignores the exit and times out.
    const bool uninterruptible = ioctl(wait_done_uninterruptible, 30, elapsed) == -110 && elapsed >= 25 * ms;
    // Outside a module call the platform reports nothing; the completion a
    // later task gives is there for the next wait (nothing was consumed).
    bool outside = !sched::module_call_interrupted() && device->arm_done(1).ok();
    {
        const u64 start = now();
        outside = outside && file->operations->ioctl(*file, call, wait_done, 1000) == 0 && now() - start < 1000 * ms;
    }
    if (auto status = device->stop_done(); !status)
    {
        return restore(status);
    }
    if (auto status = scheduler.kill_process(process->pid()); !status)
    {
        return restore(status);
    }
    if (auto status = device->drop_anon(file); !status)
    {
        return restore(status);
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return restore(status);
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return restore(status);
    }
    runtime_kernel = previous_kernel;
    const bool pass = completed && interrupted && uninterruptible && outside;
    const auto pass_fail = [](bool ok) { return ok ? "pass" : "fail"; };
    emit("OK_MODULE_CALL_SIGNALS scope=hardware completed=");
    emit(pass_fail(completed));
    emit(" interrupted=");
    emit(pass_fail(interrupted));
    emit(" uninterruptible=");
    emit(pass_fail(uninterruptible));
    emit(" outside=");
    emit(pass_fail(outside));
    emit(" completed_ms=");
    emit_number(completed_ms);
    emit(" interrupted_ms=");
    emit_number(interrupted_ms);
    emit(" lock_violations=");
    emit_number(violations() - violations_before);
    emit(" result=");
    emit(pass ? "pass" : "fail");
    emit("\n");
    return pass ? Status::success() : Status::fault("module call signal check failed");
}
} // namespace runtime_detail
} // namespace ok::user::native
#endif

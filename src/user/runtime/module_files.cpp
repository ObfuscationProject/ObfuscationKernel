// Module files (docs/modules/module-files.md): ioctl, read, write and poll
// on descriptors that name a native module's file, for both personalities
// (the Linux adapter forwards ioctl here and reaches read and write through
// the shared native calls). Each call pins its descriptor, takes a reference
// on the file and calls the module with no kernel lock held; the module
// serializes itself.
#include "private.hpp"

#include "ok/core/module_services.hpp"
#include "ok/fs/module_file_table.hpp"

#include <optional>

// Weak: hosted runtime builds link no module services (no frame is a module
// page) and their mock backends need not model driver-backed pages; nothing is
// mapped there, so neither is reached.
namespace ok
{
Result<memory::PhysicalFrame> native_module_page_of(uptr address) __attribute__((weak));
namespace arch::execution
{
Status insert_device_page(const AddressSpace &space, const PageMapping &page) __attribute__((weak));
Result<usize> clear_device_pages(const AddressSpace &space, uptr address, usize pages) __attribute__((weak));
} // namespace arch::execution
} // namespace ok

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

// ---- Row 15: driver-backed user mappings ----------------------------------

constinit ModuleMappings module_mappings{};

uptr RuntimeMappingBackend::clear(const void *owner, uptr address, usize pages)
{
    const auto &resources = *static_cast<const sched::ProcessResources *>(owner);
    const auto space = sched::read_native_space(resources);
    if (&hw::clear_device_pages == nullptr) return 0;
    static_cast<void>(hw::clear_device_pages(space, address, pages));
    return space.root;
}
Status RuntimeMappingBackend::insert(const void *owner, const hw::PageMapping &page)
{
    const auto &resources = *static_cast<const sched::ProcessResources *>(owner);
    if (&hw::insert_device_page == nullptr) return Status::unsupported("this backend maps no driver-backed page");
    return hw::insert_device_page(resources.native_space, page);
}
void RuntimeMappingBackend::quiesce(uptr root)
{
    static_cast<void>(smp::quiesce_root(root));
}
Status RuntimeMappingBackend::reference(ModuleFile *file)
{
    return fs::kernel_module_files.reference(file);
}
Status RuntimeMappingBackend::put(ModuleFile *file)
{
    return fs::kernel_module_files.put(file);
}

Status remove_module_range(sched::ProcessResources &resources, uptr begin, uptr end)
{
    return module_mappings.drain([&](ModuleMappings::Pending &pending, usize &cursor) {
        return module_mappings.remove(&resources, begin, end, pending, cursor);
    });
}

namespace
{
// A module page frame (row 2): the kernel addresses it like a record's
// frame on every profile. Device memory (a BAR aperture) is not accepted yet.
bool module_page_frame(const memory::PhysicalFrame &frame)
{
    if (&native_module_page_of == nullptr || !frame.address || (frame.address & (hw::page_size - 1))) return false;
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
// One page of a module file mapping: prepare under mm, the module's fault
// with no lock, commit under mm; a commit that finds the area changed or
// zapped asks again. `present` when the page already had a translation.
PageFault module_page_fault(sched::ProcessResources &resources, uptr address)
{
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        std::optional<user::ModuleFaultTicket> ticket;
        bool present = false;
        {
            const sched::AddressSpaceGate::Hold hold(resources.mm);
            if (resources.mm.dead) return PageFault::none;
            ticket = module_mappings.prepare(&resources, address);
            if (!ticket) return PageFault::none;
            present = hw::user_range(resources.native_space, ticket->address, 1, false);
        }
        if (present || !ticket->flags)
        {
            static_cast<void>(fs::kernel_module_files.put(ticket->file));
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
                committed = module_mappings.commit(
                    *ticket, {0, answer.frame.address, 0, 0,
                              hw::device_page_attribute(static_cast<u8>(answer.attribute))});
                if (committed == user::ModuleCommit::installed) resources.mm.translations_changed();
            }
        }
        static_cast<void>(fs::kernel_module_files.put(ticket->file));
        if (committed == user::ModuleCommit::installed) return PageFault::installed;
        if (committed == user::ModuleCommit::failed) return PageFault::refused;
    }
    // Raced by zaps every time: the access repeats and faults again.
    return PageFault::installed;
}
} // namespace

ModuleFaultResult resolve_module_fault(sched::ProcessResources &resources, uptr address, u32 translations)
{
    switch (module_page_fault(resources, address))
    {
    case PageFault::none: return ModuleFaultResult::none;
    case PageFault::installed: return ModuleFaultResult::resolved;
    case PageFault::refused: return ModuleFaultResult::bus_error;
    case PageFault::not_permitted: return ModuleFaultResult::segmentation;
    case PageFault::present:
        // Another thread installed it after this entry began (resume), or the
        // access needs more than the mapping permits.
        return resources.mm.translation_sequence.load(std::memory_order_acquire) != translations
                   ? ModuleFaultResult::resolved
                   : ModuleFaultResult::segmentation;
    }
    return ModuleFaultResult::segmentation;
}

usize populate_module_pages(sched::ProcessResources &resources, uptr address, usize size)
{
    if (!size || address < hw::user_begin || address >= hw::user_end || size > hw::user_end - address) return 0;
    if (!module_mappings.occupied(&resources, address, address + size)) return 0;
    usize installed = 0;
    for (uptr page = address & ~uptr{hw::page_size - 1}; page < address + size; page += hw::page_size)
    {
        const auto result = module_page_fault(resources, page);
        if (result == PageFault::installed) ++installed;
        else if (result == PageFault::refused || result == PageFault::not_permitted) break;
    }
    return installed;
}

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
                    bool &complete, i64 &result, bool positioned)
{
    const PipeVector vector{a[1], a[2]};
    return module_file_vector_io(kernel, process, a[0], {&vector, 1}, writing, complete, result,
                                 positioned ? std::optional<u64>{a[3]} : std::nullopt);
}

// read, write, pread64, pwrite64, readv and writev (module-files.md). Each
// segment is one call of the module's read or write, as Linux's
// do_loop_readv_writev; the position starts at the pread/pwrite offset (0
// for the stream calls) and advances by what the module transferred. Only
// the first segment of a blocking read parks the caller; a later -EAGAIN or
// short transfer ends the call with what was transferred.
bool module_file_vector_io(Kernel &kernel, sched::ProcessControlBlock &process, uptr fd,
                           std::span<const PipeVector> vectors, bool writing, bool &complete, i64 &result,
                           std::optional<u64> offset)
{
    auto target = module_target(kernel, process, fd);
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
    u64 position = offset ? *offset : 0;
    auto &operations = *file.value()->operations;
    const auto transfer = [&](const PipeVector &vector) {
        u64 at = position;
        const i64 moved = writing ? operations.write(*file.value(), call, vector.base, vector.length, at)
                                  : operations.read(*file.value(), call, vector.base, vector.length, at);
        return moved;
    };
    i64 total = 0;
    result = 0;
    for (usize index = 0; index < vectors.size(); ++index)
    {
        if (!vectors[index].length && vectors.size() > 1) continue;
        i64 moved = transfer(vectors[index]);
        if (index == 0 && park && moved == eagain)
        {
            // Link the wait, then ask again: a wake between the module's first
            // -EAGAIN and the link is seen by the second read (spec 4.3 A3).
            auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::device_read,
                                                                   fs::module_file_wait_key(target.handle));
            if (!ticket) moved = error(ticket.status());
            else if ((moved = transfer(vectors[index])) == eagain)
            {
                complete = false; // The re-dispatched call replaces it.
                result = eagain;
                static_cast<void>(fs::kernel_module_files.put(file.value()));
                return true;
            }
            else static_cast<void>(kernel.scheduler().complete_wait(ticket.value(), sched::WaitCompletion::cancelled));
        }
        if (moved < 0)
        {
            result = total ? total : moved;
            break;
        }
        total += moved;
        position += static_cast<u64>(moved);
        result = total;
        if (static_cast<usize>(moved) < vectors[index].length) break;
    }
    static_cast<void>(fs::kernel_module_files.put(file.value()));
    return true;
}

// mmap of a module file (row 15): MAP_SHARED only; the module validates the
// request with no lock held, then the kernel places an area that shows the
// module's object and owns a file reference. No page is mapped until touched.
bool module_file_mmap(Kernel &kernel, sched::ProcessControlBlock &process, const std::array<uptr, 6> &a, i64 &result)
{
    if (a[3] & posix::map_ANONYMOUS) return false;
    const auto target = module_target(kernel, process, a[4]);
    if (!target.named()) return false;
    if (!target.handle)
    {
        result = -OK_EBADF;
        return true;
    }
    // Private (copy-on-write) mappings of module objects are refused.
    if (!(a[3] & posix::map_SHARED) || (a[3] & ~uptr(posix::map_SHARED | posix::map_FIXED)) || !a[1] ||
        (a[5] & (hw::page_size - 1)) || a[1] > hw::user_end - hw::user_begin)
    {
        result = -OK_EINVAL;
        return true;
    }
    const uptr protection = a[2];
    if (!target.description->readable || ((protection & posix::prot_WRITE) && !target.description->writable))
    {
        result = -OK_EACCES;
        return true;
    }
    constexpr uptr linux_prot_exec = 0x4;
    const bool executable = (protection & linux_prot_exec) && process.resources().personality == sched::UserPersonality::linux;
    if ((protection & ~uptr(posix::prot_READ | posix::prot_WRITE | linux_prot_exec)) ||
        ((protection & linux_prot_exec) && !executable) || (executable && (protection & posix::prot_WRITE)))
    {
        result = -OK_EINVAL;
        return true;
    }
    u8 flags = protection ? u8{hw::page_read} : u8{0};
    if (protection & posix::prot_WRITE) flags |= hw::page_write;
    if (executable) flags |= hw::page_execute;
    auto file = fs::kernel_module_files.acquire(target.handle);
    if (!file)
    {
        result = -OK_EBADF;
        return true;
    }
    const usize size = (a[1] + hw::page_size - 1) & ~uptr{hw::page_size - 1};
    const auto call = module_call(kernel, process, *target.description);
    const ModuleMapRequest request{a[5], size, static_cast<u32>(protection), static_cast<u32>(a[3])};
    ModuleMapping mapping{};
    result = file.value()->operations->mmap(*file.value(), call, request, mapping);
    if (result < 0)
    {
        static_cast<void>(fs::kernel_module_files.put(file.value()));
        return true;
    }
    // The area owns this reference from here; a failure closes the mapping
    // the module granted.
    auto placed = native_mmap_module(process.resources(), a[0], size, (a[3] & posix::map_FIXED) != 0, file.value(),
                                     mapping.object, mapping.first_page, flags);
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

// The definition of the weak zap hook (ok/user/module_mappings.hpp), qualified
// so it is the function the header declares.
ok::Status ok::user::native::zap_module_mappings(const void *object, u64 first_page, u64 pages)
{
    auto zapped = module_mappings.zap(object, first_page, pages);
    return zapped ? Status::success() : zapped.status();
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
Status check_module_user_mappings(Kernel &kernel)
{
    using namespace test::files_fixture;
    auto &loader = native_module_loader();
    auto &scheduler = kernel.scheduler();
    if (!loader.bound()) return Status::not_initialized("module loader is not bound");
    const std::span<const std::byte> image{ok_module_fixture_files_begin,
                                           static_cast<usize>(ok_module_fixture_files_end - ok_module_fixture_files_begin)};
    if (image.size() < 64) return Status::not_found("files fixture module image is not embedded");
    const auto violations = [] {
        u64 total = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu) total += smp::lock_violation_count(cpu);
        return total;
    };
    const u64 violations_before = violations();
    const usize users_before = page_pool.user_count();
    const usize frames_before = kernel.memory().frames().free_frames();
    // The fixed slot table of the SMP backends is allocated by the first
    // space and kept (execution_spaces.hpp): the backend's table pages are
    // accounted apart.
    const usize tables_before = hw::ownership_report().table_pages;
    auto *const previous_kernel = runtime_kernel;
    runtime_kernel = &kernel; // uaccess recovery finds the test processes' spaces.
    const auto restore = [&](Status status) {
        runtime_kernel = previous_kernel;
        return status;
    };
    if (auto loaded = loader.load(image); !loaded) return restore(loaded.status());
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference) return restore(reference.status());
    auto *device = static_cast<FilesFixtureDevice *>(reference.value().object);
    auto buffer = device->make_buffer(0x40);
    if (!buffer) return restore(buffer.status());
    ModuleFile *const file = buffer.value();

    // Two processes with an address space each (one anonymous page).
    sched::ProcessControlBlock *processes[2]{};
    for (auto &process : processes)
    {
        auto made = scheduler.create_process("module-mappings-check", {});
        if (!made) return restore(made.status());
        process = scheduler.find(made.value());
        // A first space, as an image install gives one: one private page.
        auto &resources = process->resources();
        Pages pages;
        if (auto status = allocate(pages, hw::user_begin, hw::page_read | hw::page_write); !status)
            return restore(status);
        auto space = create_page_space(pages);
        if (!space) return restore(space.status());
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        sched::publish_native_space(resources, space.value());
        resources.native_pages = std::move(pages);
    }
    auto &parent = processes[0]->resources();
    auto &child = processes[1]->resources();
    const auto space_of = [](sched::ProcessResources &resources) { return sched::read_native_space(resources); };
    const auto read_byte = [&](sched::ProcessResources &resources, uptr address, u8 &value) {
        return uaccess::copy_from_user(space_of(resources), &value, address, 1).ok();
    };

    // mmap as module_file_mmap does it: the module validates, the area takes
    // a file reference. A request past the object is the module's refusal.
    const ModuleCall call{&parent.native_space, static_cast<u32>(processes[0]->pid()), 0, 0, 0, 0, 0, 0, 0};
    ModuleMapping mapping{};
    const bool refused = file->operations->mmap(*file, call, {buffer_offset + 2 * hw::page_size, hw::page_size,
                                                              posix::prot_READ, posix::map_SHARED},
                                                mapping) == -22;
    const i64 granted = file->operations->mmap(
        *file, call, {buffer_offset, 2 * hw::page_size, posix::prot_READ | posix::prot_WRITE, posix::map_SHARED},
        mapping);
    if (granted < 0) return restore(Status::fault("the fixture refused the buffer mapping"));
    if (auto status = fs::kernel_module_files.reference(file); !status) return restore(status);
    auto placed = native_mmap_module(parent, 0, 2 * hw::page_size, false, file, mapping.object, mapping.first_page,
                                     hw::page_read | hw::page_write);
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
        resolve_module_fault(parent, address + 5, parent.mm.translation_sequence.load()) == ModuleFaultResult::resolved &&
        hw::user_range(space_of(parent), address, hw::page_size, true);
    u8 value{};
    const bool copied = read_byte(parent, address + 5, value) && value == 0x40;
    // A kernel copy into the untouched second page: the recovery asks the
    // module, and the write lands in the module's page.
    const u8 written = 0x99;
    const bool populated = uaccess::copy_to_user(space_of(parent), address + hw::page_size + 7, &written, 1).ok() &&
                           device->buffer_byte(1, 7) == 0x99;

    // fork: the child's copy (map_open), faulted on its own.
    const bool forked =
        module_mappings
            .drain([&](ModuleMappings::Pending &pending, usize &cursor) {
                return module_mappings.copy(&parent, &child, pending, cursor);
            })
            .ok() &&
        device->map_counts().opens == 1 && !hw::user_range(space_of(child), address, 1) &&
        resolve_module_fault(child, address, child.mm.translation_sequence.load()) == ModuleFaultResult::resolved &&
        read_byte(child, address, value) && value == 0x40;

    // The module moves the buffer: every translation goes in both processes
    // before unmap_mapping_range returns; the next accesses fault the new
    // contents back.
    const bool zapped = device->move_buffer(0x60).ok() && !hw::user_range(space_of(parent), address, 1) &&
                        !hw::user_range(space_of(parent), address + hw::page_size, 1) &&
                        !hw::user_range(space_of(child), address, 1);
    const bool refaulted = read_byte(parent, address + hw::page_size + 7, value) && value == 0x61 &&
                           read_byte(child, address + 9, value) && value == 0x60;

    // mprotect to read-only: translations go; a fault installs read-only, and
    // a write fault on it is not permitted.
    bool protected_ok = native_mprotect(parent, address, 2 * hw::page_size, posix::prot_READ).ok() &&
                        !hw::user_range(space_of(parent), address, 1);
    const u32 sequence = parent.mm.translation_sequence.load();
    protected_ok = protected_ok && resolve_module_fault(parent, address, sequence) == ModuleFaultResult::resolved &&
                   hw::user_range(space_of(parent), address, 1, false) &&
                   !hw::user_range(space_of(parent), address, 1, true);
    const u32 after = parent.mm.translation_sequence.load();
    protected_ok = protected_ok && resolve_module_fault(parent, address, after) == ModuleFaultResult::segmentation;
    // A cut of the mapping by mprotect is refused.
    protected_ok = protected_ok &&
                   native_mprotect(parent, address, hw::page_size, posix::prot_READ).code() == StatusCode::invalid_argument;

    // munmap of the first page trims the parent's area (no close); exit of
    // both closes the rest, once per mapping.
    const bool unmapped = native_munmap(parent, address, hw::page_size).ok() && module_mappings.areas_of(&parent) == 1 &&
                          device->map_counts().closes == 0 && !hw::user_range(space_of(parent), address, 1) &&
                          resolve_module_fault(parent, address, parent.mm.translation_sequence.load()) ==
                              ModuleFaultResult::none;
    const auto faults = device->map_counts().faults;
    for (auto *process : processes) release_process_memory(*process);
    const auto counts = device->map_counts();
    const bool closed = counts.closes == 2 && counts.opens == 1 && counts.mmaps == 2 && counts.refused == 1 &&
                        module_mappings.areas_of(&parent) == 0 && module_mappings.areas_of(&child) == 0;
    for (auto *process : processes)
        if (auto status = scheduler.kill_process(process->pid()); !status) return restore(status);
    if (auto status = device->drop_anon(file); !status) return restore(status);
    if (auto status = device->drop_buffer(); !status) return restore(status);
    if (auto status = loader.release_device(reference.value()); !status) return restore(status);
    if (auto status = loader.unload(module_name); !status) return restore(status);
    runtime_kernel = previous_kernel;
    const usize frames_after = kernel.memory().frames().free_frames();
    const usize tables_after = hw::ownership_report().table_pages;
    const bool balanced = page_pool.user_count() == users_before && tables_after >= tables_before &&
                          frames_after + (tables_after - tables_before) == frames_before;
    const bool pass = refused && lazy && faulted && copied && populated && forked && zapped && refaulted &&
                      protected_ok && unmapped && closed;
    const auto pass_fail = [](bool ok) { return ok ? "pass" : "fail"; };
    emit("OK_MODULE_USER_MAPPINGS scope=hardware lazy="); emit(pass_fail(lazy));
    emit(" fault="); emit(pass_fail(faulted));
    emit(" copy="); emit(pass_fail(copied));
    emit(" populate="); emit(pass_fail(populated));
    emit(" fork="); emit(pass_fail(forked));
    emit(" zap="); emit(pass_fail(zapped));
    emit(" refault="); emit(pass_fail(refaulted));
    emit(" protect="); emit(pass_fail(protected_ok));
    emit(" munmap="); emit(pass_fail(unmapped));
    emit(" close="); emit(pass_fail(closed));
    emit(" faults="); emit_number(faults);
    emit(" closes="); emit_number(counts.closes);
    emit(" lock_violations="); emit_number(violations() - violations_before);
    emit(" frames="); emit(balanced ? "balanced" : "leaked");
    if (!balanced)
    {
        emit(" free_before="); emit_number(frames_before);
        emit(" free_after="); emit_number(frames_after);
        emit(" table_pages_before="); emit_number(tables_before);
        emit(" table_pages_after="); emit_number(tables_after);
    }
    emit(" result="); emit(pass && balanced ? "pass" : "fail");
    emit("\n");
    return pass && balanced ? Status::success() : Status::fault("driver-backed user mapping check failed");
}
} // namespace runtime_detail
} // namespace ok::user::native
#endif


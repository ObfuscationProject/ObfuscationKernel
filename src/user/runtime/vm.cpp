// Native page pool, address-space retirement, mmap/mprotect/munmap/brk and fork copies.
#include "../../fs/mapped_file.hpp"
#ifdef OK_KERNEL_FREESTANDING
#include "../../arch/user_clock_access.hpp"
#include "../../arch/user_clock_elf.hpp"
#include "ok/arch/realtime.hpp"
#endif
#include "image_cache.hpp"
#include "linux_rseq.hpp"
#include "ok/audio/node.hpp"
#include "ok/fs/display_node.hpp"
#include "ok/uapi/window.h"
#include "private.hpp"
#ifdef OK_MEMORY_PRESSURE
#include "packed_pages.hpp"
#endif

namespace ok::user::native
{
inline namespace runtime_detail
{
#ifdef OK_KERNEL_FREESTANDING
namespace
{
constexpr bool linker_pool_required = false; // Frames come from the kernel allocator over discovered RAM.
} // namespace
#else
namespace
{
constexpr bool linker_pool_required = true; // Hosted backing, never firmware evidence.
} // namespace
#endif
namespace
{
constexpr usize kernel_object_pages = poll_object_pages + futex_object_pages + pipe_read_object_pages
                                      + pipe_write_object_pages + pty_wait_object_pages + child_wait_object_pages
                                      + native_udp_receive_pages + linux_udp_receive_pages;
// Only hosted fixtures reserve all object quotas simultaneously.
constexpr usize hosted_page_count = kernel_object_pages + kernel_object_pages / 15 + 1024;
alignas(
    4096
) std::array<std::array<std::byte, hw::page_size>, linker_pool_required ? hosted_page_count : 0> physical_pages;
memory::FrameAllocator native_frames;
memory::FrameMetadataStorage<linker_pool_required ? hosted_page_count : 1> native_frame_metadata;
} // namespace

NativePagePool page_pool;
#ifdef OK_KERNEL_FREESTANDING
#include "clock_pages.inc"
#endif
SharedMemoryFiles shared_files;
#ifdef OK_KERNEL_FREESTANDING
namespace
{
Status memory_preparation = Status::not_initialized("native memory not prepared at entry");
bool memory_preparation_attempted{};
} // namespace
#endif
RetirementRows quarantined_spaces{};
constinit smp::FineLock<smp::LockRank::mm_retire> mm_retire_lock{};
constinit std::atomic<u32> quarantine_live{};

namespace
{
using RetireGuard = decltype(mm_retire_lock)::Guard;

void count_live(bool add)
{
    const auto live = quarantine_live.load(std::memory_order_relaxed);
    quarantine_live.store(add ? live + 1 : live - 1, std::memory_order_relaxed);
}
} // namespace

Status prepare_retirement(usize owners)
{
    const RetireGuard guard(mm_retire_lock);
    return quarantined_spaces.provision(2 * owners + 1);
}

QuarantinedSpace* reserve_quarantine()
{
    const RetireGuard guard(mm_retire_lock);
    return quarantined_spaces.reserve();
}

void cancel_quarantine(QuarantinedSpace& saved)
{
    const RetireGuard guard(mm_retire_lock);
    saved.reserved = false;
    quarantined_spaces.recycle(saved);
}

void publish_quarantine(QuarantinedSpace& saved, const hw::AddressSpace& space, bool table_retired, bool pin_complete)
{
    const RetireGuard guard(mm_retire_lock);
    if (!saved.used)
    {
        count_live(true);
    }
    saved.space = space;
    saved.used = true;
    saved.reserved = false;
    saved.busy = true;
    saved.table_retired = table_retired;
    saved.pin_complete = pin_complete;
}

QuarantinedSpace* claim_quarantine(const hw::AddressSpace& space, bool retired_only)
{
    const RetireGuard guard(mm_retire_lock);
    if (!quarantine_live.load(std::memory_order_relaxed))
    {
        return nullptr;
    }
    for (auto& saved : quarantined_spaces)
    {
        if (saved.used && !saved.busy && (!retired_only || saved.table_retired)
            && (space.root == 0 || same_space(saved.space, space)))
        {
            saved.busy = true;
            return &saved;
        }
    }
    return nullptr;
}

void unclaim_quarantine(QuarantinedSpace& saved)
{
    const RetireGuard guard(mm_retire_lock);
    saved.busy = false;
    if (!saved.used && !saved.reserved)
    {
        quarantined_spaces.recycle(saved);
    }
}

void set_quarantine_state(QuarantinedSpace& saved, bool table_retired, bool pin_complete)
{
    const RetireGuard guard(mm_retire_lock);
    saved.table_retired = table_retired;
    saved.pin_complete = pin_complete;
}

bool space_quarantined(const hw::AddressSpace& space)
{
    const RetireGuard guard(mm_retire_lock);
    for (const auto& saved : quarantined_spaces)
    {
        if (saved.used && saved.space.root && same_space(saved.space, space))
        {
            return true;
        }
    }
    return false;
}

static_assert(kernel_object_pages < hosted_page_count);

namespace
{
// Translation tables and mapping metadata grow with the processes they serve:
// beside the runtime objects, the reserve holds a sixteenth of the frames free
// at activation, at least 256. User pages never take reserved frames.
constexpr usize object_reserve_pages(usize free)
{
    const auto reserve = free / 16 > 256 ? free / 16 : 256;
#ifdef OK_KERNEL_FREESTANDING
    return reserve;
#else
    return kernel_object_pages + reserve;
#endif
}

constexpr usize kernel_reserve_pages = object_reserve_pages(hosted_page_count);
} // namespace

static_assert(kernel_reserve_pages < hosted_page_count);

void emit_pool_stats()
{
    emit("\nOK_NATIVE_FRAMES version=3 source=");
    emit(page_pool.source() == NativePagePool::Source::qualified_firmware ? "firmware" : "linker");
    emit(" used=");
    emit_number(page_pool.used_count());
    emit(" total=");
    emit_number(page_pool.total_count());
    emit(" allocations=");
    emit_number(page_pool.allocations());
    emit(" releases=");
    emit_number(page_pool.releases());
    emit(" pinned=");
    emit_number(page_pool.pinned_count());
    emit(" user=");
    emit_number(page_pool.user_count());
    emit(" objects=");
    emit_number(page_pool.object_count());
    emit(" free=");
    emit_number(page_pool.free_count());
    emit(" pending=");
    emit_number(page_pool.pending_count());
    emit(" reserve=");
    emit_number(page_pool.kernel_reserve_count());
    emit(" user_limit=");
    emit_number(page_pool.user_capacity_count());
    emit(" object_quarantine=");
    emit_number(page_pool.quarantined_kernel_page_count());
    emit("\n");
    const auto files = shared_files.ledger();
    emit("OK_NATIVE_SHARED_FILES_LEDGER version=1 files=");
    emit_number(files.files);
    emit(" aliases=");
    emit_number(files.aliases);
    emit(" retiring_files=");
    emit_number(files.retiring_files);
    emit(" retained_frames=");
    emit_number(files.retained_frames);
    emit(" reserved_cells=");
    emit_number(files.reserved_cells);
    emit("\n");
    if (copy_on_write_fork)
    {
        emit("OK_NATIVE_COW version=1 shared=");
        emit_number(copy_on_write_stats.shared.load(std::memory_order_relaxed));
        emit(" copied=");
        emit_number(copy_on_write_stats.copied.load(std::memory_order_relaxed));
        emit(" reused=");
        emit_number(copy_on_write_stats.reused.load(std::memory_order_relaxed));
        emit("\n");
    }
    report_open_refusals();
}

void report_open_refusals()
{
    // Only after a refusal (ENFILE): a session that fits prints nothing new.
    static usize reported{};
    if (!runtime_kernel || runtime_kernel->scheduler().open_table_refusals() == reported)
    {
        return;
    }
    const auto tables = runtime_kernel->scheduler().open_tables_usage();
    const auto refused = tables.descriptions.refused + tables.unix_endpoints.refused + tables.pipes.refused;
    reported = refused;
    const auto table = [](std::string_view name, const sched::SchedulerState::OpenTableUsage& usage)
    {
        emit(name);
        emit_number(usage.used);
        emit("/");
        emit_number(usage.peak);
        emit("/");
        emit_number(usage.refused);
    };
    emit("OK_NATIVE_OPEN_TABLES version=1 form=used/peak/refused");
    table(" descriptions=", tables.descriptions);
    table(" unix_endpoints=", tables.unix_endpoints);
    table(" pipes=", tables.pipes);
    emit("\n");
}

Status activate_pool([[maybe_unused]] Kernel* kernel)
{
    if (page_pool.source() != NativePagePool::Source::inactive)
    {
        return Status::success();
    }
    const auto activate = [](memory::FrameAllocator& frames, NativePagePool::Source source, usize reserve, bool share)
    {
        const auto status = page_pool.activate(frames, source, reserve, frames.free_frames() - reserve, share);
        if (status)
        {
            ipc::sysv::objects.limits = ipc::sysv::ShmLimits::from_pool(page_pool.user_capacity_count());
        }
        return status;
    };
#ifdef OK_KERNEL_FREESTANDING
    if (!memory_preparation)
    {
        return memory_preparation;
    }
    if constexpr (!linker_pool_required)
    {
        if (!kernel)
        {
            kernel = runtime_kernel;
        }
        if (!kernel)
        {
            return Status::not_initialized("native page pool requires its kernel allocator");
        }
        // Shared with every other kernel owner: user pages may take what is
        // free at activation outside the kernel-object reserve.
        auto& frames = kernel->memory().frames();
        const auto reserve = object_reserve_pages(frames.free_frames());
        if (frames.free_frames() <= reserve)
        {
            return Status::no_memory("discovered RAM cannot hold the native kernel-object reserve");
        }
        return activate(frames, NativePagePool::Source::qualified_firmware, reserve, true);
    }
#endif
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(physical_pages.data()),
        sizeof(physical_pages),
        memory::RegionType::usable
    };
    if (auto status = native_frames.initialize({&region, 1}, hw::page_size, native_frame_metadata.bytes); !status)
    {
        return status;
    }
    return activate(native_frames, NativePagePool::Source::linker_reserved, kernel_reserve_pages, false);
}
#ifdef OK_ENABLE_TEST_POINTS
Status check_runtime_objects()
{
    constexpr usize samples = 64;
    constexpr usize sample_pages = (samples + PollObjects::slots_per_page - 1) / PollObjects::slots_per_page;
    std::array<memory::ObjectHandle, samples> handles{};
    usize count{};
    Status result{};
    const auto users_before = page_pool.user_count();
    const auto objects_before = page_pool.object_count();
    for (; count < handles.size(); ++count)
    {
        auto created = poll_objects.create();
        if (!created)
        {
            result = created.status();
            break;
        }
        handles[count] = created.value();
        auto resolved = poll_objects.resolve(handles[count]);
        if (!resolved)
        {
            result = resolved.status();
            ++count;
            break;
        }
        auto& record = *resolved.value();
        const auto backing = reinterpret_cast<uptr>(&record) & ~uptr{hw::page_size - 1};
        if (record.pid || record.count || page_pool.owns(backing) || page_pool.handle(backing))
        {
            result = Status::fault("kernel object initialization or purpose failed");
            ++count;
            break;
        }
        record.pid = static_cast<sched::ProcessId>(count + 1);
        record.fds[0].fd = static_cast<i32>(count + 117);
    }
    if (result && samples == sched::max_user_threads)
    {
        auto excess = poll_objects.create();
        if (excess)
        {
            static_cast<void>(poll_objects.destroy(excess.value()));
            result = Status::fault("kernel object limit was not enforced");
        }
        else if (excess.status().code() != StatusCode::no_memory)
        {
            result = excess.status();
        }
    }
    if (result)
    {
        if (page_pool.object_count() != objects_before + sample_pages || page_pool.user_count() != users_before)
        {
            result = Status::fault("kernel object page accounting failed");
        }
        for (usize i = 0; i < count; ++i)
        {
            auto resolved = poll_objects.resolve(handles[i]);
            if (!resolved || resolved.value()->pid != i + 1 || resolved.value()->fds[0].fd != static_cast<i32>(i + 117))
            {
                result = Status::fault("kernel object writes did not survive allocation");
            }
        }
    }
    for (usize i = 0; i < count; ++i)
    {
        if (auto status = poll_objects.destroy(handles[i]); !status && result)
        {
            result = status;
        }
        if (poll_objects.resolve(handles[i]))
        {
            result = Status::fault("destroyed kernel object remains resolvable");
        }
    }
    if (auto status = poll_objects.trim_empty_pages(); !status && result)
    {
        result = status;
    }
    if (page_pool.object_count() != objects_before)
    {
        result = Status::fault("kernel object test retained backing");
    }
    emit("OK_NATIVE_OBJECTS version=1 scope=kernel status=");
    emit(result ? "pass" : "fail");
    emit(" records=");
    emit_number(count);
    emit(" pages=");
    emit_number(sample_pages);
    emit(" slots_per_page=");
    emit_number(PollObjects::slots_per_page);
    emit(" remaining=");
    emit_number(page_pool.object_count() - objects_before);
    emit("\n");
    return result;
}
#endif
bool same_space(const hw::AddressSpace& a, const hw::AddressSpace& b)
{
    return a.root == b.root && a.slot == b.slot && a.generation == b.generation;
}

// A translation writer (remap, protect, destroy) on a published space runs
// holding its owner's mm (translation_writer_asserts).
void check_translation_writer(
    [[maybe_unused]] const sched::ProcessResources& resources,
    [[maybe_unused]] const char* site
)
{
    if constexpr (smp::lock_debug_enabled)
    {
        if (!resources.mm.owned_by_current_cpu())
        {
            smp::count_check(smp::KernelCheck::translation_writer, site);
        }
    }
}

namespace
{
// The process whose live space `space` is: almost always the caller this
// CPU's slot names; otherwise (a copy into another process's space) the
// kernel lock holder finds it among the processes.
sched::ProcessControlBlock* space_owner(const hw::AddressSpace& space)
{
    if (!runtime_kernel || !space.root)
    {
        return nullptr;
    }
    auto& scheduler = runtime_kernel->scheduler();
    if (const auto cpu = smp::current_cpu(); cpu < scheduler.cpu_count())
    {
        if (const auto& slot = scheduler.cpu_slot(cpu);
            slot.process && slot.process->pid() == slot.pid
            && same_space(sched::read_native_space(slot.process->resources()), space))
        {
            return slot.process;
        }
    }
    for (auto& process : scheduler.processes())
    {
        if (same_space(sched::read_native_space(process.resources()), space))
        {
            return &process;
        }
    }
    return nullptr;
}

constexpr u8 shm_named = 8, shm_shared = 16, shm_readonly = 32, shm_revoked = hw::PageMapping::shm_revoked,
             shm_pending = 128, shm_access = 7;

usize record_at(const Pages& pages, uptr address);
bool ordinary(const hw::PageMapping& page);

namespace disk
{
void mark_alias(u16 slot);
} // namespace disk

} // namespace

#ifdef OK_MEMORY_PRESSURE
#include "pressure.inc"
#endif
#include "demand.inc"

// The old frames stay owned until the backend drains all changed leaves.
// Single faults use the scalar path, as do aliases with a dirty callback.
Status copy_withheld_batch(sched::ProcessResources& resources, usize first, usize count)
{
    auto& pages = resources.native_pages;
    std::array<Mapping, fault_batch> saved;
    std::array<memory::PhysicalFrame, fault_batch> old, frames;
    std::array<u8, fault_batch> exclusive;
    if (!pages.exact_frames() || !count || count > fault_batch || first >= pages.size() || count > pages.size() - first)
    {
        return Status::fault("invalid withheld range");
    }
    if (auto status = page_pool.inspect_private({pages.frame(first), count}, exclusive); !status)
    {
        return status;
    }
    usize prepared = 0;
    const auto rollback = [&](Status status)
    {
        for (usize i = 0; i < prepared; ++i)
        {
            if (frames[i].address != old[i].address)
            {
                if (auto released = page_pool.release_reference(frames[i]); !released)
                {
                    runtime_failure = released;
                }
            }
            pages[first + i] = saved[i];
        }
        return status;
    };
    for (; prepared < count; ++prepared)
    {
        const usize index = first + prepared;
        auto& page = pages[index];
        const auto* token = pages.frame(index);
        if (token->address != page.physical_address)
        {
            return rollback(Status::fault("withheld range lost its frame"));
        }
        saved[prepared] = page;
        frames[prepared] = old[prepared] = *token;
        if (page.image || !exclusive[prepared])
        {
            auto frame = page_pool.allocate_frame();
            if (!frame)
            {
                return rollback(frame.status());
            }
            frames[prepared] = frame.value();
            auto* destination = reinterpret_cast<uptr*>(frame.value().address);
            const auto* source = reinterpret_cast<const uptr*>(token->address);
            bulk::copy(destination, source, hw::page_size);
            page.physical_address = frame.value().address;
            page.image = nullptr;
        }
        settle_access(page, intended_access(page), true);
    }
    if (auto status = pages.publish_slice(
            resources.native_space,
            first,
            std::span{saved}.first(count),
            std::span{frames}.first(count)
        );
        !status)
    {
        return rollback(status);
    }
    Status result{};
    usize release = 0;
    for (usize i = 0; i < count; ++i)
    {
        const bool copied = old[i].address != frames[i].address;
        if (copied)
        {
            old[release++] = old[i];
        }
        CopyOnWriteStats::bump(copied ? copy_on_write_stats.copied : copy_on_write_stats.reused);
        if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
        {
            smp::detail::owner_add(copied ? smp::evidence_cpus[cpu].cow_copied : smp::evidence_cpus[cpu].cow_reused);
        }
    }
    for (usize i = 0; i < release;)
    {
        usize consumed{};
        auto status = page_pool.release_unmapped({old.data() + i, release - i}, consumed);
        i += consumed;
        if (!status || i < release)
        {
            result = status ? Status::fault("file alias in private range") : status;
            ++i;
        }
    }
    return result;
}

// Holding the owner's mm: makes every withheld page of the range writable
// that an access could reach, from `address` up to its first page that is
// not mapped readable (a copy stops there). Returns how many it resolved. The
// cost is bounded by the mapped pages, never by `size`: the walk ends at the
// first hole and the records are visited once.
Result<usize> resolve_withheld(
    sched::ProcessResources& resources,
    const hw::AddressSpace& space,
    uptr address,
    usize size,
    usize known = Pages::capacity
)
{
    usize resolved{};
    // A later batch may fail after earlier translations already changed.
    const auto published = [&](usize count)
    {
        if (!resolved && count)
        {
            resources.mm.translations_changed();
        }
        resolved += count;
    };
    check_translation_writer(resources, "withheld write resolution");
    // A range outside the user window fails whatever is resolved.
    if (resources.mm.dead || !size || address < hw::user_begin || address >= hw::user_end
        || size > hw::user_end - address)
    {
        return resolved;
    }
    const uptr first = address & ~(hw::page_size - 1);
    const uptr limit = address + size;
    uptr end = first;
    // The common case is a complete, short write. Long requests still
    // stop at the first inaccessible page.
    if (limit - first <= fault_batch * hw::page_size && hw::user_range(space, first, limit - first))
    {
        end = limit;
    }
    else
    {
        while (end < limit && hw::user_range(space, end, 1))
        {
            end += hw::page_size;
        }
    }
    auto& pages = resources.native_pages;
    for (usize index = known == Pages::capacity ? record_at(pages, first) : known;
         index < pages.size() && pages[index].virtual_address < end;
         ++index)
    {
        const auto& page = pages[index];
        if (!page.copy_on_write)
        {
            continue;
        }
        if (ordinary(page))
        {
            auto& record = pages[index];
            disk::mark_alias(record.shm_slot);
            const auto old = record;
            settle_access(record, intended_access(old), true);
            if (auto status = hw::remap(space, record); !status)
            {
                record = old;
                return status;
            }
            published(1);
            continue;
        }
        usize count = 1;
        while (count < fault_batch && index + count < pages.size() && pages[index + count].virtual_address < end
               && pages[index + count].copy_on_write && !ordinary(pages[index + count]))
        {
            ++count;
        }
        if (count > 1)
        {
            if (auto status = copy_withheld_batch(resources, index, count); !status)
            {
                return status;
            }
            published(count);
            index += count - 1;
            continue;
        }
        auto changed = resolve_copy_on_write_at(pages, space, index, page_pool);
        if (!changed)
        {
            return changed.status();
        }
        published(changed.value());
    }
    return resolved;
}

auto retry_after_reclaim(sched::ProcessResources& caller, auto attempt)
{
    const auto before = page_pool.cache_pressure();
    auto result = attempt();
    if (!result && result.status().code() == StatusCode::no_memory && runtime_failure
        && page_pool.cache_pressure() != before && !caller.vm().mm.owned_by_current_cpu())
    {
        // The failed attempt has dropped mm and returned all staged ownership.
        wait_cache_reclaim();
        return attempt();
    }
    return result;
}

Result<bool> fault_once(
    sched::ProcessResources& caller,
    const hw::Trap& trap,
    u32 translations,
    bool* file,
    bool pinned = false
)
{
    auto& resources = caller.vm();
    if (!smp::check_class_wait(__func__))
    {
        return false;
    }
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return false;
    }
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.fault_holds;
#endif
    const auto space = resources.native_space;
    const auto& pages = resources.native_pages;
    const uptr address = trap.fault_address & ~uptr{hw::page_size - 1};
#ifdef OK_MEMORY_PRESSURE
    if (resources.unfunded == address)
    {
        if (pinned)
        {
            return false;
        }
        resources.unfunded = 0;
    }
#endif
    const auto index = record_at(pages, address);
    const auto* page = index < pages.size() && pages[index].virtual_address == address ? &pages[index] : nullptr;
    if (pinned)
    {
        // Leave stack growth, revocation, sampling and providers to dispatch.
        if (!page || page->attribute || page->shm || page->aged || page->sampled_access)
        {
            return false;
        }
        // The inherited initial stack predates mmap. Its COW token
        // goes through the same private-frame inspection as anonymous data.
        const bool write =
            trap.error_code == 7 && !page->deferred && page->copy_on_write && page->flags == hw::page_read;
        const bool missing = page->private_anonymous && (trap.error_code == 4 || trap.error_code == 6)
                             && (page->deferred & ~7) == Mapping::demand_zero && (page->deferred & hw::page_read)
                             && (trap.error_code == 4 || (page->deferred & hw::page_write));
        // A deferred archive slice has permanent bytes and needs no provider.
        // Accept only a non-present user read or a fetch from executable text.
        if (page->image)
        {
            constexpr auto read = Mapping::demand_image | hw::page_read;
            const bool executable = page->deferred == (read | hw::page_execute);
            if (!page->reservation() || (page->deferred != read && !executable)
                || (trap.error_code != 4 && !(executable && trap.error_code == 20)))
            {
                return false;
            }
        }
        else if (!write && !missing)
        {
            return false;
        }
    }
    // Module areas never overlap native records. Revocation needs the provider
    // gate before mm, so drop mm and revalidate there.
    if (file && (!page || (page->shm & shm_revoked)))
    {
        *file = true;
        return false;
    }
    if (!page)
    {
        if (auto grown = grow_stack(resources, trap.fault_address); !grown || grown.value())
        {
            if (!grown && grown.status().code() != StatusCode::no_memory)
            {
                runtime_failure = grown.status();
            }
            return grown ? Result<bool>{true} : Result<bool>{grown.status()};
        }
    }
#ifdef OK_MEMORY_PRESSURE
    else if (page->aged && page->flags)
    {
        // Software-managed reference bits can fault after sampling.
        if (auto status = hw::remap(space, *page); !status)
        {
            return status;
        }
        resources.native_pages[index].aged = false;
        resources.native_pages[index].recent = true;
        resources.mm.translations_changed();
        return true;
    }
    else if (page->sampled_access)
    {
        auto restored = restore_sample(resources, index);
        if (!restored)
        {
            return restored;
        }
        resources.native_pages[index].recent = true;
        return true;
    }
#endif
    else if (page->deferred && !page->guarded() && (intended_access(*page) & hw::page_read))
    {
        auto populated = populate_batch(resources, index, pages.size());
#ifdef OK_MEMORY_PRESSURE
        if (populated)
        {
            resources.native_pages[index].recent = true;
        }
#endif
        return populated ? Result<bool>{true} : Result<bool>{populated.status()};
    }
    else if (page->copy_on_write)
    {
        auto resolved = resolve_withheld(resources, space, trap.fault_address, 1, index);
        if (!resolved)
        {
            if (resolved.status().code() != StatusCode::no_memory)
            {
                runtime_failure = resolved.status();
            }
            return resolved.status();
        }
        if (resolved.value())
        {
            return true;
        }
    }
    // Another CPU changed a translation in place since this entry began: the
    // fault may have met the page unmapped while its new frame was installed,
    // or still withheld while another thread resolved it. Holding mm, that
    // writer is done; the access repeats if the page is accessible now. (A fault the change did not cause faults again,
    // and with no further change it is not resumed twice.)
    if (pinned || resources.mm.translation_sequence.load(std::memory_order_relaxed) == translations)
    {
        return false;
    }
    if (hw::user_range(space, trap.fault_address, 1))
    {
        return true;
    }
    // A shrink on another CPU revoked the page after resolve_shm_fault() had
    // passed it on. The repeated access faults there again, which restores the
    // page (the shrink failed, or the file grew back) or ends in SIGBUS.
    return page && (page->shm & shm_revoked);
}
} // namespace

bool resolve_user_fault(
    sched::ProcessResources& caller,
    const hw::Trap& trap,
    u32 translations,
    ModuleFaultResult* file
)
{
    bool slow = false;
    auto result =
        retry_after_reclaim(caller, [&] { return fault_once(caller, trap, translations, file ? &slow : nullptr); });
    if (slow)
    {
        *file = resolve_file_fault(caller, trap.fault_address, translations);
        if (*file != ModuleFaultResult::none)
        {
            return false;
        }
        result = retry_after_reclaim(caller, [&] { return fault_once(caller, trap, translations, nullptr); });
    }
#ifdef OK_MEMORY_PRESSURE
    if (!result && result.status().code() == StatusCode::no_memory && runtime_failure
        && defer_shortage(caller.vm(), trap.fault_address))
    {
        return true;
    }
#endif
    return result && result.value();
}

namespace
{
// Serialize named mapping publication, fork and exit with a truncate walk.
// Each address space is inspected under its own mm, one at a time.
constexpr auto shm_rank = smp::LockRank::shm;
static_assert(smp::LockRank::block_request < shm_rank && shm_rank < smp::LockRank::mm);
using ShmGate = smp::ServingGate<shm_rank>;
constinit ShmGate shm_gate{};
constinit sched::ProcessResources* shm_owners{};

bool ordinary(const hw::PageMapping& page)
{
    return (page.shm & (shm_named | shm_shared)) == shm_shared;
}

namespace disk
{
void detach(u16 slot);
} // namespace disk

Status drop_mapping(const hw::PageMapping& page)
{
    if (ordinary(page))
    {
        disk::detach(page.shm_slot);
        return {};
    }
    return shared_files.release_mapping(page.shm_slot);
}

Status remember_shm(sched::ProcessResources& resources)
{
    if (!resources.shm_previous)
    {
        if (shm_owners)
        {
            shm_owners->shm_previous = &resources.shm_next;
        }
        resources.shm_next = shm_owners;
        resources.shm_previous = &shm_owners;
        shm_owners = &resources;
    }
    return {};
}
} // namespace

void release_address_space(sched::ProcessResources& resources)
{
    // Exit only queues dirty pages. The step drains them outside the kernel lock.
    std::optional<ShmGate::Guard> mappings(std::in_place, shm_gate);
    if (!mappings->status())
    {
        runtime_failure = mappings->status();
        return;
    }
    if (!resources.shm_previous && !smp::kernel_lock.owned_by_current_cpu())
    {
        mappings.reset();
    }
    if (mappings && resources.shm_previous)
    {
        *resources.shm_previous = resources.shm_next;
        if (resources.shm_next)
        {
            resources.shm_next->shm_previous = resources.shm_previous;
        }
        resources.shm_next = nullptr;
        resources.shm_previous = nullptr;
    }
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    auto space = resources.native_space;
    release(space, resources.native_pages);
    sched::publish_native_space(resources, space);
    resources.mm.dead = true;
}

namespace
{
Status release_page_reference(const memory::PhysicalFrame& frame, bool& consumed)
{
    consumed = false;
    // Only frames marked as file pages have an alias in the file table.
    if (page_pool.file_location(frame))
    {
#ifdef OK_PROCESS_COST_MODEL
        ++process_cost.aliases;
#endif
        return shared_files.release_alias(frame, consumed);
    }
    const auto status = page_pool.release_reference(frame);
    consumed = status.ok();
    return status;
}

Status release_page_reference(const memory::PhysicalFrame& frame)
{
    bool consumed{};
    return release_page_reference(frame, consumed);
}

Status retain_page_reference(const memory::PhysicalFrame& frame)
{
    return page_pool.file_location(frame) ? shared_files.retain_alias(frame) : page_pool.retain_shared(frame);
}

const memory::PhysicalFrame* saved_frame(const Pages& pages, const hw::PageMapping& page)
{
    const auto* frame = pages.frame(page);
    return frame && frame->address == page.physical_address && page_pool.valid(*frame) ? frame : nullptr;
}
} // namespace

const memory::PhysicalFrame* owned_frame(const Pages& pages, const hw::PageMapping& page)
{
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.owners;
#endif
    const auto* frame = pages.frame(page);
    return frame && frame->address == page.physical_address && page_pool.referenced(*frame) ? frame : nullptr;
}

namespace
{
// Records are in ascending address order: the first one at or above `address`.
usize record_at(const Pages& pages, uptr address)
{
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.lookups;
#endif
    usize low = 0, high = pages.size();
    while (low < high)
    {
        const usize middle = low + (high - low) / 2;
        if (pages[middle].virtual_address < address)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    return low;
}

Status clear_quarantine(QuarantinedSpace& saved)
{
    if (auto status = saved.pages.clear(); !status)
    {
        return status;
    }
    // The emptied slot goes back free once its claimant unclaims it.
    const RetireGuard guard(mm_retire_lock);
    if (saved.used)
    {
        count_live(false);
    }
    saved.space = {};
    saved.used = false;
    saved.reserved = false;
    saved.table_retired = false;
    saved.pin_complete = false;
    return {};
}

Status discharge_owners(QuarantinedSpace& saved, bool whole)
{
    using Ownership = QuarantinedSpace::Ownership;
    Status result{};
    // Whole spaces have no pins. Only a failed discharge needs a retry log.
    bool tracking = !whole;
    auto record = [&](usize first, usize end, bool consumed)
    {
        if (!tracking)
        {
            if (consumed)
            {
                return;
            }
            for (usize i = 0; i < first; ++i)
            {
                if (!(i % 64))
                {
                    smp::rcu_checkpoint();
                }
                saved.state(i) = u8(Ownership::discharged);
            }
            tracking = true;
        }
        for (usize i = first; i < end; ++i)
        {
            if (whole)
            {
                saved.state(i) = u8(consumed ? Ownership::discharged : Ownership::pending);
            }
            else if (consumed)
            {
                saved.ownership(i) = Ownership::discharged;
            }
        }
    };
    for (usize index = 0; index < saved.pages.size(); ++index)
    {
        smp::rcu_checkpoint();
        const auto& page = saved.pages[index];
        if (!whole && saved.ownership(index) != Ownership::pending)
        {
            continue;
        }
#ifdef OK_MEMORY_PRESSURE
        if (page.packed())
        {
            auto status = packed_pages.drop(page_pool, page.block_id);
            record(index, index + 1, status.ok());
            if (!status && result)
            {
                result = status;
            }
            continue;
        }
#endif
        if (cold_segment(page))
        {
            record(index, index + 1, true);
            continue;
        }
        if (page.reservation())
        {
            usize next = index + 1;
            while (next < saved.pages.size() && next - index < 64 && saved.pages[next].reservation()
                   && !saved.pages[next].packed() && !cold_segment(saved.pages[next])
                   && (whole || saved.ownership(next) == Ownership::pending))
            {
                ++next;
            }
            const auto status = page_pool.cancel_user(next - index);
            record(index, next, status.ok());
            if (!status && result)
            {
                result = status;
            }
            index = next - 1;
            continue;
        }
        // Whole-space teardown validated every exact token before destroying the table.
        const auto* frame = whole ? saved.pages.frame(index) : owned_frame(saved.pages, page);
        if (!frame)
        {
            if (result)
            {
                result = Status::fault("quarantine lost exact owner discharge authority");
            }
            record(index, index + 1, false);
            continue;
        }
        if (whole && !page.shm)
        {
            usize end = index + 1;
            while (end < saved.pages.size() && end - index < 64 && !saved.pages[end].deferred && !saved.pages[end].shm)
            {
                ++end;
            }
            usize count{};
#ifdef OK_PROCESS_COST_MODEL
            ++process_cost.release_batches;
#endif
            const auto status = page_pool.release_unmapped({frame, end - index}, count);
            record(index, index + count, true);
            if (!status)
            {
                index += count;
                record(index, index + 1, false);
                if (result)
                {
                    result = status;
                }
                continue;
            }
            if (count)
            {
                index += count - 1;
                continue;
            }
        }
        bool consumed{};
        const auto status = release_page_reference(*frame, consumed);
        // An alias can be consumed before canonical-file retirement fails.
        record(index, index + 1, consumed);
        if (consumed && page.shm)
        {
            if (auto dropped = drop_mapping(page); !dropped && result)
            {
                result = dropped;
            }
        }
        if (!status && result)
        {
            result = status;
        }
    }
    if (!result && !tracking)
    {
        // A provider failed after consuming its alias. There is nothing to retry here.
        saved.reset(Ownership::discharged);
    }
    return result;
}

} // namespace

// The caller owns every record, with a retired table and no quarantine pins.
Status retire_validated_pages(QuarantinedSpace& saved)
{
    if (auto status = discharge_owners(saved, true); !status)
    {
        static_cast<void>(finish_quarantine(saved, false));
        return status;
    }
    const auto status = clear_quarantine(saved);
    if (!status)
    {
        // Only metadata remains. A retry must never revisit the released owners.
        saved.reset(QuarantinedSpace::Ownership::discharged);
    }
    return status;
}

Status discharge_quarantine(QuarantinedSpace& saved, bool all, uptr begin, usize size)
{
    using Ownership = QuarantinedSpace::Ownership;
    for (usize index = 0; (all || size) && index < saved.pages.size(); ++index)
    {
        smp::rcu_checkpoint();
        const auto& page = saved.pages[index];
        const bool selected = all || (size && page.virtual_address >= begin && page.virtual_address - begin < size);
        if (selected && saved.ownership(index) == Ownership::borrowed)
        {
            saved.ownership(index) = Ownership::pending;
        }
    }
    if (!saved.pin_complete && !saved.table_retired)
    {
        return Status::busy("quarantine cannot discharge an incompletely pinned native table");
    }
    return discharge_owners(saved, false);
}

Status finish_quarantine(QuarantinedSpace& saved, bool retry_owners)
{
    if (!saved.table_retired)
    {
        return Status::busy("quarantined native table still borrows mapping metadata");
    }
    Status result = retry_owners ? discharge_quarantine(saved) : Status{};
    for (usize index = 0; saved.pinned_count && index < saved.pages.size(); ++index)
    {
        smp::rcu_checkpoint();
        if (saved.ownership(index) == QuarantinedSpace::Ownership::pending)
        {
            continue;
        }
        if (!saved.pin_held(index))
        {
            continue;
        }
        const auto* frame = saved_frame(saved.pages, saved.pages[index]);
        if (!frame)
        {
            if (result)
            {
                result = Status::fault("quarantine lost exact pin retirement authority");
            }
            continue;
        }
        const auto status = page_pool.unpin(*frame);
        if (status)
        {
            saved.pin_held(index) = false;
            --saved.pinned_count;
        }
        else if (result)
        {
            result = status;
        }
    }
    for (usize index = 0; index < saved.pages.size(); ++index)
    {
        smp::rcu_checkpoint();
        if (saved.ownership(index) == QuarantinedSpace::Ownership::pending || saved.pin_held(index))
        {
            return result ? Status::busy("quarantine still owns failed frame retirement") : result;
        }
    }
    const auto cleared = clear_quarantine(saved);
    return !cleared ? cleared : result;
}

Status retry_quarantined_retirement()
{
    Status result{};
    if (quarantine_live.load(std::memory_order_relaxed) == 0)
    {
        return result;
    }
    // Pop one retired slot at a time under the lock; finish it outside.
    QuarantinedSpace* claimed{};
    auto remaining = quarantine_live.load(std::memory_order_relaxed);
    while (remaining--)
    {
        auto* saved = claim_quarantine({}, true);
        if (!saved)
        {
            break;
        }
        saved->retry_next = claimed;
        claimed = saved;
        if (auto status = finish_quarantine(*saved); !status && result)
        {
            result = status;
        }
    }
    while (claimed)
    {
        auto* row = claimed;
        claimed = row->retry_next;
        unclaim_quarantine(*row);
    }
    if (!result)
    {
        runtime_failure = result;
    }
    return result;
}

// A range transaction reserves retry metadata before acquiring data ownership
// or publishing replacement tables.
class PageRetirementReservation final : private NonCopyable
{
public:
    PageRetirementReservation(const PageRetirementReservation&) = delete;
    PageRetirementReservation& operator=(const PageRetirementReservation&) = delete;
    PageRetirementReservation& operator=(PageRetirementReservation&&) = delete;

    PageRetirementReservation(PageRetirementReservation&& other) noexcept
        : saved_(std::exchange(other.saved_, nullptr))
    {
    }

    ~PageRetirementReservation()
    {
        if (saved_)
        {
            cancel_quarantine(*saved_);
        }
    }

    [[nodiscard]] static Result<PageRetirementReservation> reserve()
    {
        if (auto* saved = reserve_quarantine())
        {
            return PageRetirementReservation{*saved};
        }
        return Status::no_memory("native range retirement bookkeeping is full");
    }

    // A successful splice saved exactly the validated, now unreachable slice.
    Status release_validated(Pages& pages)
    {
        if (!saved_ || !saved_->reserved || saved_->used)
        {
            return Status::fault("native range retirement reservation lost its owner");
        }
        auto& saved = *std::exchange(saved_, nullptr);
        saved.pages = std::move(pages);
        saved.pinned_count = 0;
        publish_quarantine(saved, {}, true, true);
        const auto status = retire_validated_pages(saved);
        unclaim_quarantine(saved);
        return status;
    }

    // Releases the pages of [begin, begin + size) that only `pages` still names,
    // and the directory with them. Its other records are copies of live ones.
    Status release_range(Pages& pages, uptr begin, usize size)
    {
        return release_selected(pages, begin, size, [](const auto&) { return true; });
    }

    template <typename Selected>
    Status release_selected(Pages& pages, uptr begin, usize size, Selected selected)
    {
        if (!saved_ || !saved_->reserved || saved_->used)
        {
            return Status::fault("native range retirement reservation lost its owner");
        }
        auto& saved = *saved_;
        pages.keep(record_at(pages, begin), record_at(pages, begin + size));
        saved.pages = std::move(pages);
        saved.pinned_count = 0;
        saved.reset(QuarantinedSpace::Ownership::borrowed);
        for (usize index = 0; index < saved.pages.size(); ++index)
        {
            if (selected(saved.pages[index]))
            {
                saved.ownership(index) = QuarantinedSpace::Ownership::pending;
            }
        }
        publish_quarantine(saved, {}, true, true);
        saved_ = nullptr;
        const auto discharged = discharge_quarantine(saved);
        const auto retired = finish_quarantine(saved, false);
        unclaim_quarantine(saved);
        if (!discharged)
        {
            return discharged;
        }
        return retired;
    }

private:
    explicit PageRetirementReservation(QuarantinedSpace& saved)
        : saved_(&saved)
    {
    }

    QuarantinedSpace* saved_{};
};

namespace
{
Status quarantine(const hw::AddressSpace& space, Pages& pages)
{
    if (space_quarantined(space))
    {
        if (pages.empty())
        {
            return Status::success();
        }
        runtime_failure = Status::already_exists("native space is already quarantined");
        __builtin_trap();
    }
    if (auto* reserved = reserve_quarantine())
    {
        auto& saved = *reserved;
        saved.pages = std::move(pages);
        saved.reset(QuarantinedSpace::Ownership::borrowed);
        saved.pinned_count = 0;
        publish_quarantine(saved, space, false, false);
        Status status{};
        for (usize index = 0; index < saved.pages.size() && status; ++index)
        {
            if (saved.pages[index].reservation())
            {
                continue;
            }
            const auto* frame = owned_frame(saved.pages, saved.pages[index]);
            if (!frame)
            {
                status = runtime_failure = Status::fault("quarantine lost its exact mapping frame");
            }
            else if (status = page_pool.pin(*frame); !status)
            {
                // Retain the metadata and every ownership edge. No alias may
                // be discharged while this borrow is incompletely pinned.
                runtime_failure = status;
            }
            else
            {
                saved.pin_held(index) = true;
                ++saved.pinned_count;
            }
        }
        if (status)
        {
            set_quarantine_state(saved, false, true);
        }
        unclaim_quarantine(saved);
        return status;
    }
    // Returning here would destroy the caller's metadata while an unretired
    // backend may still borrow its view. This is a backend slot-contract breach.
    runtime_failure = Status::overflow("native retirement quarantine exhausted");
    __builtin_trap();
}

Status forget_quarantine(const hw::AddressSpace& space)
{
    if (!space.root)
    {
        return {};
    }
    auto* saved = claim_quarantine(space, false);
    if (!saved)
    {
        return {};
    }
    set_quarantine_state(*saved, true, saved->pin_complete);
    const auto status = finish_quarantine(*saved);
    unclaim_quarantine(*saved);
    if (!status)
    {
        runtime_failure = status;
    }
    return status;
}

Status retire_space(hw::AddressSpace& space, Pages& pages)
{
    const auto previous = space;
    if (previous.root)
    {
        if (auto* saved = claim_quarantine(previous, true))
        {
            unclaim_quarantine(*saved);
            space = {};
            return forget_quarantine(previous);
        }
    }
    if (auto status = hw::destroy_space(space); !status)
    {
        if (auto retained = quarantine(previous, pages); !retained)
        {
            runtime_failure = retained;
            return retained;
        }
        runtime_failure = status;
        return status;
    }
    return forget_quarantine(previous);
}
} // namespace

void release(hw::AddressSpace& space, Pages& pages)
{
    if (auto status = validate_page_owners(pages); !status)
    {
        runtime_failure = status;
        return;
    }
    if (space.root != 0 && !retire_space(space, pages))
    {
        // A failed final retirement transferred the owner into quarantine.
        // Every user frame becomes pending while its borrowed view is pinned.
        if (pages.empty())
        {
            if (auto* saved = claim_quarantine(space, false))
            {
                if (auto status = discharge_quarantine(*saved, true); !status)
                {
                    runtime_failure = status;
                }
                unclaim_quarantine(*saved);
            }
        }
        return;
    }
    if (pages.empty())
    {
        if (auto status = pages.clear(); !status)
        {
            runtime_failure = status;
        }
        return;
    }
    // Reserve bounded retry bookkeeping before consuming any ownership edge,
    // including when no hardware table was ever created for these staged pages.
    if (auto* reserved = reserve_quarantine())
    {
        auto& saved = *reserved;
        saved.pages = std::move(pages);
        saved.pinned_count = 0;
        publish_quarantine(saved, space, true, true);
        const auto retired = retire_validated_pages(saved);
        unclaim_quarantine(saved);
        if (!retired)
        {
            runtime_failure = retired;
        }
        return;
    }
    runtime_failure = Status::no_memory("native frame retirement bookkeeping is full");
}

// A borrower has no table or frame references of its own. Stop publishing
// its handle before allowing any lender thread to retire the root.
void release_vfork(sched::ProcessControlBlock& process)
{
    auto& resources = process.resources();
    if (!resources.vfork_memory)
    {
        if (const auto caller = std::exchange(resources.vfork_claimer, 0))
        {
            runtime_kernel->scheduler().resume_vfork(process.parent_pid(), caller, process.pid());
        }
        return;
    }
    const auto claimer = resources.vfork_claimer;
    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        sched::publish_native_space(resources, {});
        resources.vfork_memory = nullptr;
        resources.vfork_claimer = 0;
    }
    runtime_kernel->scheduler().unfreeze(process.parent_pid(), claimer);
}

// Process teardown: the address space and its pages (release_address_space,
// under the mm gate), then the dumb buffers
// the process owns in seat0 (sealed page-pool files whose last aliases the
// address space just dropped); seat0's lease ends with them.
void release_process_memory(sched::ProcessControlBlock& process, bool frozen_exit)
{
    // Fork and descriptor passing can keep a module file alive past exit.
    if (audio::lifecycle.exit)
    {
        audio::lifecycle.exit(static_cast<u32>(process.pid()));
    }
    release_vfork(process);
    {
        const smp::ProcessWork work{smp::ProcessPhase::destroy, frozen_exit};
        release_address_space(process.resources());
    }
    sysv_release(process, true);
    // Module file mappings close once the space is gone (map_close may wait).
    if (auto status = module_mappings.detach(&process.resources()); !status && runtime_failure)
    {
        runtime_failure = status;
    }
    if (auto status = retire_display_owner(process.pid()); !status && runtime_failure)
    {
        runtime_failure = status;
    }
}

Status allocate(Pages& pages, uptr address, u8 flags, bool shared, std::span<std::byte>* unpublished)
{
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return status;
    }
#endif
    if (auto status = pages.reserve(page_pool, pages.size() + 1, true); !status)
    {
        return status;
    }
    auto frame = page_pool.allocate_frame();
    if (!frame)
    {
        return frame.status();
    }
    std::span bytes{reinterpret_cast<std::byte*>(frame.value().address), hw::page_size};
    if (!unpublished || shared)
    {
#ifdef OK_PROCESS_COST_MODEL
        process_cost.zero_bytes += bytes.size();
#endif

        NativePagePool::clear_pages(frame.value().address, 1);
    }
    if (shared)
    {
        if (auto status = page_pool.mark_shared(frame.value()); !status)
        {
            static_cast<void>(page_pool.release_reference(frame.value()));
            return status;
        }
    }
    auto status = pages.push_back({address, frame.value().address, flags}, frame.value());
    if (!status)
    {
        static_cast<void>(page_pool.release_reference(frame.value()));
        if (status.code() == StatusCode::already_exists)
        {
            return Status::invalid_argument("ELF pages overlap");
        }
    }
    else if (unpublished)
    {
        *unpublished = bytes;
    }
    return status;
}

static Status validate_page_range(const Pages& pages, usize first, usize last, bool creating, ImageFrames* range)
{
    if (!pages.empty() && !pages.exact_frames())
    {
        return Status::fault("native address space requires exact mapping frame tokens");
    }
    bool accessible = false;
    while (first < last)
    {
        smp::rcu_checkpoint();
        const usize limit = first + 64 < last ? first + 64 : last;
        if (pages[first].deferred)
        {
            do
            {
                const auto& token = *pages.frame(first);
                if (!pages[first].reservation() || token.owner || token.generation || token.address || token.index)
                {
                    return Status::fault("invalid native page reservation");
                }
                ++first;
            } while (first < limit && pages[first].deferred);
            continue;
        }
        usize end = first;
        do
        {
            const auto& page = pages[end];
            if (pages.frame(end)->address != page.physical_address)
            {
                return Status::fault("native page lost its frame token");
            }
            if (range)
            {
                if (page.physical_address < range->first)
                {
                    range->first = page.physical_address;
                }
                if (page.physical_address > range->last)
                {
                    range->last = page.physical_address;
                }
            }
            accessible |= page.flags != 0;
            ++end;
        } while (end < limit && !pages[end].deferred);
#ifdef OK_PROCESS_COST_MODEL
        ++process_cost.owner_batches;
        process_cost.checked_frames += end - first;
#endif
        if (auto status = page_pool.check_user_frames({pages.frame(first), end - first}); !status)
        {
            return status;
        }
        first = end;
    }
    if (creating && !accessible)
    {
        return Status::no_memory("native address space requires accessible image pages");
    }
    return {};
}

Status validate_page_owners(const Pages& pages, bool creating, ImageFrames* range)
{
    return validate_page_range(pages, 0, pages.size(), creating, range);
}

Result<hw::AddressSpace> create_page_space(const Pages& pages, ImageFrames* range)
{
    if (auto status = validate_page_owners(pages, true, range); !status)
    {
        return status;
    }
    return hw::create_space(pages.view());
}

namespace
{

Result<usize> native_page_length(usize length)
{
    if (length == 0 || length > ~usize{0} - (hw::page_size - 1))
    {
        return Status::invalid_argument("invalid native VM length");
    }
    return (length + hw::page_size - 1) & ~(hw::page_size - 1);
}

// Linux PROT_EXEC. The native UAPI defines no executable protection, so only
// Linux-personality processes (whose dynamic loader maps shared objects) may
// request it.
constexpr uptr linux_prot_EXEC = 0x4;

Result<u8> native_page_flags(uptr protection, bool write_implies_read = false, bool executable = false)
{
    // Every current architecture backend requires read permission on a
    // writable PTE. The sealed-file adapter admits PROT_WRITE with that
    // existing read/write representation, rather than promising write-only PTEs.
    if (write_implies_read && protection == posix::prot_WRITE)
    {
        return static_cast<u8>(posix::prot_READ | posix::prot_WRITE);
    }
    // Executable pages are readable on every backend, as PROT_EXEC implies
    // PROT_READ on Linux; writable executable pages stay forbidden (W^X).
    if (executable && (protection == linux_prot_EXEC || protection == (posix::prot_READ | linux_prot_EXEC)))
    {
        return static_cast<u8>(hw::page_read | hw::page_execute);
    }
    if (protection != posix::prot_NONE && protection != posix::prot_READ
        && protection != (posix::prot_READ | posix::prot_WRITE))
    {
        return (protection & linux_prot_EXEC) && (protection & posix::prot_WRITE) && executable
                   ? Result<u8>{Status::denied("writable executable pages are forbidden")}
                   : Result<u8>{Status::invalid_argument(
                         "native VM supports none, read, read/write or read/execute protection"
                     )};
    }
    return static_cast<u8>(protection);
}

bool valid_native_range(uptr address, usize length)
{
    return address >= hw::user_begin && address < hw::user_end && (address & (hw::page_size - 1)) == 0
           && length <= hw::user_end - address;
}

bool reserved_image_range(const sched::ProcessResources& resources, uptr address, usize length)
{
#ifdef OK_KERNEL_FREESTANDING
    if (resources.personality == Personality::linux && clock_pages_ready() && arch::vclock::overlaps(address, length))
    {
        return true;
    }
#endif
#ifdef OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE
    // The caller already checked this complete interval against the user window.
    return resources.personality == Personality::linux && length
           && address < private_signal_code_address + hw::page_size
           && (address >= private_signal_code_address || length > private_signal_code_address - address);
#else
    static_cast<void>(resources);
    static_cast<void>(address);
    static_cast<void>(length);
    return false;
#endif
}

bool owns_pool_page(const Pages& pages, const hw::PageMapping& page)
{
    return page.reservation() || owned_frame(pages, page) != nullptr;
}
} // namespace

#include "mapped_pages.inc"

bool shared_pool_page(const Pages& pages, const hw::PageMapping& page)
{
    return page.deferred ? (page.deferred & hw::PageMapping::demand_shared) != 0
                         : owned_frame(pages, page) && page_pool.is_shared(page.physical_address);
}

// The lowest address the main stack may reach: its soft limit below its end,
// and at most an eighth of the window that automatic placement uses. The
// stack's own begin when the limit leaves no room to grow.
uptr stack_floor(const sched::ProcessResources& resources)
{
    constexpr u64 most = (hw::user_end - hw::layout_base) / 8;
    const u64 limit = resources.limits.stack.current & ~u64{hw::page_size - 1};
    const uptr floor = resources.stack_end - static_cast<uptr>(limit < most ? limit : most);
    return resources.stack_end && floor < resources.stack_begin ? floor : resources.stack_begin;
}

namespace
{
bool occupied_range(const sched::ProcessResources& resources, uptr address, usize size)
{
    const auto& pages = resources.native_pages;
    const auto end = record_at(pages, address + size);
    return (end && pages[end - 1].virtual_address >= address)
           || resources.memory.unbacked_bytes(address, address + size);
}

// Count records under mm so partial unmaps and fixed replacements return
// their charge without maintaining a separate lifetime for the accounting.
bool admits_locked_pages(const sched::ProcessResources& caller, uptr begin, uptr end, usize count)
{
    const auto limit = caller.limits.other[8].current / hw::page_size;
    if (count > limit)
    {
        return false;
    }
    if (limit >= Pages::capacity)
    {
        return true;
    }
    for (const auto& page : caller.vm().native_pages)
    {
        if (page.locked && (page.virtual_address < begin || page.virtual_address >= end) && ++count > limit)
        {
            return false;
        }
    }
    return true;
}

usize virtual_pages(const sched::ProcessResources& resources)
{
    return resources.native_pages.size() + resources.memory.unbacked_bytes() / hw::page_size;
}

// The lowest free range of `size` bytes above the conventional ELF base that
// touches neither a record, a module file mapping nor the room the main stack
// may still grow into, 0 when none is left.
uptr first_fit(const sched::ProcessResources& resources, usize size)
{
    uptr address = hw::layout_base + 16 * 1024 * 1024;
    usize index = resources.memory.first_ending_after(address);
    while (valid_native_range(address, size))
    {
        // The areas ascend and cover every record, so a large one is one step.
        uptr next = 0;
        for (const auto* area = resources.memory.area(index); area && area->base < address + size;
             area = resources.memory.area(++index))
        {
            if (area->base + area->length > address)
            {
                next = area->base + area->length;
                break;
            }
        }
        if (address < resources.stack_end && address + size > stack_floor(resources) - stack_gap
            && resources.stack_end > next)
        {
            next = resources.stack_end;
        }
        // The module table is walked whole, so only for a place that is free
        // otherwise.
        if (!next)
        {
            next = module_mappings.past(&resources, address, size);
            if (next <= address)
            {
                return address;
            }
        }
        address = next;
    }
    return 0;
}

// Whether a mapping there would stand in the main stack or the gap below it. A
// hint into them is not taken, as on Linux; MAP_FIXED is.
bool meets_stack(const sched::ProcessResources& resources, uptr address, usize size)
{
    return address < resources.stack_end && address + size > resources.stack_begin - stack_gap;
}

usize area_permissions(const Pages& pages, const hw::PageMapping& page)
{
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.areas;
#endif
    return memory::page_user | ((page.shm & shm_revoked) ? page.shm & shm_access : intended_access(page))
           | ((page.shm ? (page.shm & shm_shared) != 0 : !page.private_anonymous && shared_pool_page(pages, page))
                  ? static_cast<usize>(memory::page_shared)
                  : usize{0});
}
} // namespace

// The areas of `pages`, whose records differ from those `previous` describes
// only in [begin, end): outside it the areas are taken over, inside it they
// come from the records. Areas ascend and neighbours of equal access are one.
static Status updated_memory_map(
    const sched::MemoryMap& previous,
    const Pages& pages,
    uptr begin,
    uptr end,
    sched::MemoryMap& map
)
{
#ifdef OK_PROCESS_COST_MODEL
    ++process_cost.map_rebuilds;
#endif
    memory::VmArea last{};
    auto flush = [&]
    {
        return !last.length || map.add_area(last).ok() ? Status::success()
                                                       : Status::no_memory("native VM area capacity exceeded");
    };
    auto add = [&](uptr base, uptr limit, usize permissions)
    {
        if (last.length && last.base + last.length == base && last.permissions == permissions)
        {
            last.length += limit - base;
            return Status::success();
        }
        auto status = flush();
        last = {base, limit - base, permissions};
        return status;
    };
    usize index = 0;
    for (; index < previous.area_count() && previous.area(index)->base < begin; ++index)
    {
        const auto& area = *previous.area(index);
        const uptr limit = area.base + area.length;
        if (auto status = add(area.base, limit < begin ? limit : begin, area.permissions); !status)
        {
            return status;
        }
        if (limit > end)
        {
            break;
        }
    }
    for (usize record = record_at(pages, begin); record < pages.size() && pages[record].virtual_address < end; ++record)
    {
        const auto& page = pages[record];
        if (auto status =
                add(page.virtual_address, page.virtual_address + hw::page_size, area_permissions(pages, page));
            !status)
        {
            return status;
        }
    }
    for (; index < previous.area_count(); ++index)
    {
        const auto& area = *previous.area(index);
        const uptr limit = area.base + area.length;
        if (limit > end)
        {
            if (auto status = add(area.base > end ? area.base : end, limit, area.permissions); !status)
            {
                return status;
            }
        }
    }
    return flush();
}

Status page_memory_map(const Pages& pages, sched::MemoryMap& map)
{
    return updated_memory_map({}, pages, hw::user_begin, hw::user_end, map);
}

namespace
{
// One mmap's frames, staged before mm (stage then build): fresh zeroed frames
// (marked shared for MAP_SHARED) or aliases of a shared file's pages, with a
// private file's bytes read in. A MAP_PRIVATE mapping of a shared file is a
// snapshot: private frames holding the file's bytes at mmap (POSIX leaves
// whether later changes of the file show through unspecified). Records are keyed by their offset in
// the range; transfer() moves them into the candidate at their final address.
// Whatever was not moved goes back when this goes, after mm was released.
class StagedRange final : private NonCopyable
{
public:
    StagedRange() = default;

    ~StagedRange()
    {
        for (usize index = 0; index < pages_.size(); ++index)
        {
            if (!pages_.retirement(index))
            {
                if (cold_segment(pages_[index]))
                {
                    continue;
                }
                if (pages_[index].reservation())
                {
                    if (auto status = page_pool.cancel_user(1); !status)
                    {
                        runtime_failure = status;
                    }
                    continue;
                }
                if (const auto* frame = pages_.frame(index))
                {
                    if (auto status = release_page_reference(*frame); !status)
                    {
                        runtime_failure = status;
                    }
                    if (pages_[index].shm)
                    {
                        if (auto status = drop_mapping(pages_[index]); !status)
                        {
                            runtime_failure = status;
                        }
                    }
                }
            }
        }
        if (auto status = pages_.clear(); !status)
        {
            runtime_failure = status;
        }
    }

    Status defer(usize size, u8 flags, bool shared)
    {
        return reserve_pages(
            pages_,
            hw::user_begin,
            size / hw::page_size,
            flags | (shared ? hw::PageMapping::demand_shared : hw::PageMapping::demand_zero)
        );
    }

    Status defer_file(usize size, u8 flags, std::span<const std::byte> bytes)
    {
        return reserve_pages(
            pages_,
            hw::user_begin,
            size / hw::page_size,
            flags | hw::PageMapping::demand_image,
            bytes
        );
    }

    Status discard_private(const Pages& pages, usize first, usize count, bool guard)
    {
        if (auto status = defer(count * hw::page_size, 0, false); !status)
        {
            return status;
        }
        for (usize i = 0; i < count; ++i)
        {
            const auto& old = pages[first + i];
            // Discarding adjacent pages must not remove an existing guard.
            pages_[i].deferred =
                (guard || old.guarded() ? Mapping::demand_guard : Mapping::demand_zero) | intended_access(old);
        }
        return {};
    }

    Status stage(
        usize size,
        u8 flags,
        bool shared,
        SharedFileHandle shared_file,
        usize offset,
        fs::Node* source,
        usize file_size,
        bool named = false,
        bool sealed_readonly = false,
        const ipc::sysv::Attachment* segment = nullptr,
        bool populate = false
    )
    {
#ifndef OK_KERNEL_FREESTANDING
        if (auto status = activate_pool(); !status)
        {
            return status;
        }
#endif
        if (auto status = pages_.reserve(page_pool, size / hw::page_size, true); !status)
        {
            return status;
        }
        for (usize mapping_offset = 0; mapping_offset < size; mapping_offset += hw::page_size)
        {
            smp::rcu_checkpoint();
            Status status{};
            if (segment && !populate)
            {
                Mapping record{hw::user_begin + mapping_offset, 0, 0};
                record.deferred = Mapping::demand_shared | flags;
                record.shm_slot = segment->id & 0x7fff;
                record.shm_page = 1 + mapping_offset / hw::page_size;
                record.sealed_readonly = sealed_readonly;
                status = pages_.push_back(record, {});
            }
            else if (named && offset + mapping_offset >= file_size)
            {
                status = allocate(pages_, mapping_offset, 0, true);
            }
            else if (shared_file && shared)
            {
                const auto index = (offset + mapping_offset) / hw::page_size;
                auto frame =
                    segment ? segment_frame(segment->id & 0x7fff, index) : shared_files.page(shared_file, index);
                if (!frame)
                {
                    status = frame.status();
                }
                else if (auto retained = shared_files.retain_alias(frame.value()); !retained)
                {
                    status = retained;
                }
                else
                {
                    status = pages_.push_back({mapping_offset, frame.value().address, flags}, frame.value());
                    if (status)
                    {
                        pages_[pages_.size() - 1].sealed_readonly = sealed_readonly;
                    }
                    if (!status)
                    {
                        static_cast<void>(shared_files.release_alias(frame.value()));
                    }
                }
            }
            else
            {
                // Private file pages wholly beyond EOF stay inaccessible.
                const bool beyond_eof = source && mapping_offset >= file_size - offset;
                std::span<std::byte> bytes;
                const bool snapshot = !shared && !beyond_eof && (source || shared_file);
                status =
                    allocate(pages_, mapping_offset, beyond_eof ? u8{0} : flags, shared, snapshot ? &bytes : nullptr);
                if (status && snapshot)
                {
                    // Only a complete snapshot is published. Zero just its EOF padding.
                    usize filled{};
                    if (shared_file)
                    {
                        auto read = shared_files.read(shared_file, offset + mapping_offset, bytes);
                        if (!read)
                        {
                            return read.status();
                        }
                        filled = read.value();
                    }
                    else
                    {
                        filled = file_size - offset - mapping_offset;
                    }
                    if (filled < bytes.size())
                    {
                        bulk::fill(bytes.data() + filled, 0, bytes.size() - filled);
#ifdef OK_PROCESS_COST_MODEL
                        process_cost.zero_bytes += bytes.size() - filled;
#endif
                    }
                }
                if (status && !source && !shared_file && !shared)
                {
                    pages_[pages_.size() - 1].private_anonymous = true;
                }
            }
            if (!status)
            {
                return status;
            }
        }
        if (shared_file || !source)
        {
            return {};
        }
        const usize remaining = file_size - offset;
        // The requested length reserves complete pages. Bytes between length
        // and the end of its final page still reflect the file up to EOF.
        const usize file_bytes = size < remaining ? size : remaining;
        usize copied = 0;
        while (copied < file_bytes)
        {
            smp::rcu_checkpoint();
            const usize chunk = file_bytes - copied < fs::max_file_data ? file_bytes - copied : fs::max_file_data;
            auto read = source->read(offset + copied, chunk);
            if (!read)
            {
                return read.status();
            }
            if (!read.value().size || read.value().size > chunk)
            {
                return Status::io_error("private file mapping changed during staging");
            }
            if (auto status = store(pages_, copied, read.value().data.data(), read.value().size); !status)
            {
                return status;
            }
            copied += read.value().size;
        }
        return {};
    }

    Status stage_file(
        sched::ProcessResources& owner,
        fs::Node& node,
        usize size,
        usize offset,
        u8 access,
        bool writable
    )
    {
        if (auto status = pages_.reserve(page_pool, size / hw::page_size, true); !status)
        {
            return status;
        }
        auto file = disk::open(node);
        if (!file)
        {
            return file.status();
        }
        for (usize at = 0; at < size; at += hw::page_size)
        {
            auto page = disk::obtain(*file.value(), offset + at);
            if (!page)
            {
                return page.status();
            }
            const auto frame = page.value()->frame;
            if (auto status = page_pool.retain_shared(frame); !status)
            {
                return status;
            }
            auto slot = disk::attach(*page.value(), owner, at);
            if (!slot)
            {
                static_cast<void>(page_pool.release_reference(frame));
                return slot.status();
            }
            hw::PageMapping record{at, frame.address, 0};
            record.shm = shm_shared | (writable ? 0 : shm_readonly);
            record.shm_slot = slot.value();
            if (offset + at >= file.value()->size)
            {
                record.shm |= shm_revoked | access;
            }
            else
            {
                settle_access(record, access, false);
            }
            if (auto status = pages_.push_back(record, frame); !status)
            {
                disk::detach(record.shm_slot);
                static_cast<void>(page_pool.release_reference(frame));
                return status;
            }
        }
        return {};
    }

    Status name(SharedFileHandle handle, usize offset, u8 attributes, usize size, u8 access)
    {
        if (auto status = shared_files.retain_mapping(handle, pages_.size()); !status)
        {
            return status;
        }
        for (usize index = 0; index < pages_.size(); ++index)
        {
            auto& page = pages_[index];
            page.shm = attributes;
            if (offset + index * hw::page_size >= size)
            {
                page.shm |= shm_revoked | access;
            }
            page.shm_slot = handle.slot;
            page.shm_page = static_cast<u32>(offset / hw::page_size + index);
        }
        return {};
    }

    void lock_pages()
    {
        for (auto& page : pages_)
        {
            page.locked = true;
        }
    }

    Pages& relocate(uptr address)
    {
        for (auto& page : pages_)
        {
            page.virtual_address = page.virtual_address - (page.deferred ? hw::user_begin : 0) + address;
            if (ordinary(page))
            {
                disk::aliases[page.shm_slot].address = page.virtual_address;
            }
        }
        return pages_;
    }

    // Moves every staged record into `candidate` at `address` plus its offset.
    Status transfer(Pages& candidate, uptr address)
    {
        for (usize index = 0; index < pages_.size(); ++index)
        {
            auto page = pages_[index];
            const auto* frame = pages_.frame(index);
            if (!frame)
            {
                return Status::fault("staged mapping lost its exact frame token");
            }
            page.virtual_address = page.virtual_address - (page.deferred ? hw::user_begin : 0) + address;
            if (ordinary(page))
            {
                disk::aliases[page.shm_slot].address = page.virtual_address;
            }
            if (auto status = candidate.push_back(page, *frame); !status)
            {
                return status;
            }
            pages_.retirement(index) = 1;
        }
        return {};
    }

private:
    Pages pages_;
};

// Makes `candidate` the process's mapping directory; its records differ from
// the present ones only in [begin, end). The space keeps its handle
// and only translations that differ change (hw::update_space), so what names
// the space (a parked call, a private signal frame, a module's mapping) is not
// concerned. On success `candidate` holds the previous records, whose frames no
// CPU reaches any more; a refusal changes nothing, except that `over_modules`
// (MAP_FIXED) may already have removed the module file mappings of the range:
// their translations must go before the page tables are updated, and that
// update can still run out of memory.
Status replace_native_pages(
    sched::ProcessResources& resources,
    Pages& candidate,
    uptr begin,
    uptr end,
    bool over_modules = false,
    const sched::MemoryMap* previous = nullptr
)
{
    smp::check_held(resources.mm, "replace_native_pages");
    check_translation_writer(resources, "replace_native_pages");
    if (candidate.empty())
    {
        return Status::no_memory("a native address space keeps at least one page");
    }
    if (!candidate.exact_frames())
    {
        return Status::fault("native address space requires exact mapping frame tokens");
    }
    sched::MemoryMap memory{&page_pool};
    if (auto status = updated_memory_map(previous ? *previous : resources.memory, candidate, begin, end, memory);
        !status)
    {
        return status;
    }
    if (over_modules)
    {
        if (auto status = remove_module_range(resources, begin, end); !status)
        {
            return status;
        }
    }
    if (auto status = hw::update_space(resources.native_space, resources.native_pages.view(), candidate.view());
        !status)
    {
        return status;
    }
    resources.native_pages.swap(candidate);
    resources.memory = std::move(memory);
    // A page that changed its frame had no translation for a moment.
    resources.mm.translations_changed();
    return Status::success();
}
} // namespace

namespace
{
// Only the replaced slice needs an undo log. The table update preflights
// all leaf allocations and drains old translations before ownership moves.
Status edit_range(
    sched::ProcessResources& resources,
    usize first,
    usize removed,
    uptr begin,
    uptr end,
    const Pages& replacement,
    Pages& saved,
    bool over_modules = false
)
{
    check_translation_writer(resources, "edit_range");
    auto& live = resources.native_pages;
    if (!live.exact_frames())
    {
        return Status::fault("native edit requires exact frame authority");
    }
    if (auto status = saved.reserve(page_pool, removed, true); !status)
    {
        return status;
    }
    if (auto status = saved.append(live, first, first + removed); !status)
    {
        return status;
    }
    if (!over_modules && (replacement.empty() || (replacement.size() == 1 && end - begin == hw::page_size)))
    {
        const auto permissions = replacement.empty() ? 0 : area_permissions(replacement, replacement[0]);
        auto status = resources.memory.edit_native(
            page_pool,
            begin,
            end,
            permissions,
            [&] { return live.splice(resources.native_space, first, removed, replacement, saved); }
        );
        if (status)
        {
            resources.mm.translations_changed();
        }
        return status;
    }
    sched::MemoryMap memory{&page_pool};
    if (auto status = updated_memory_map(resources.memory, replacement, begin, end, memory); !status)
    {
        return status;
    }
    if (over_modules)
    {
        if (auto status = remove_module_range(resources, begin, end); !status)
        {
            return status;
        }
    }
    if (auto status = live.splice(resources.native_space, first, removed, replacement, saved); !status)
    {
        return status;
    }
    resources.memory = std::move(memory);
    resources.mm.translations_changed();
    return {};
}

// Puts the staged frames at [address, address + size) in place of the `removed`
// records from `first` on, which are all the records of that range. The caller
// holds mm. A refusal gives the frames back and changes nothing but, with
// `over_modules`, what replace_native_pages names.
Status install_range(
    sched::ProcessResources& resources,
    StagedRange& staged,
    PageRetirementReservation& retirement,
    uptr address,
    usize size,
    usize first,
    usize removed,
    bool over_modules = false
)
{
    const auto& pages = resources.native_pages;
    Pages candidate;
    if (pages.size() - removed + size / hw::page_size <= pages.reserved())
    {
        auto& range = staged.relocate(address);
        auto status = edit_range(resources, first, removed, address, address + size, range, candidate, over_modules);
        if (!status || removed)
        {
            if (auto released = retirement.release_range(status ? candidate : range, address, size); !released)
            {
                runtime_failure = released;
            }
        }
        if (status)
        {
            // The live directory owns the frames now.
            range.keep(0, 0);
        }
        return status;
    }
    if (auto status = candidate.reserve(page_pool, pages.size() - removed + size / hw::page_size, true); !status)
    {
        return status;
    }
    // In address order: what stays below, the staged range, what stays above.
    if (auto status = candidate.append(pages, 0, first); !status)
    {
        return status;
    }
    // The staged frames move into the candidate; from here the candidate owns
    // them and a rollback releases its [address, address + size).
    auto status = staged.transfer(candidate, address);
    if (status)
    {
        status = candidate.append(pages, first + removed, pages.size());
    }
    if (status)
    {
        status = replace_native_pages(resources, candidate, address, address + size, over_modules);
    }
    // After a success the candidate holds the previous records: the replaced
    // frames stayed owned until no CPU reached them any more.
    if (!status || removed)
    {
        if (auto released = retirement.release_range(candidate, address, size); !released)
        {
            runtime_failure = released;
        }
    }
    if (!status)
    {
        return status;
    }
    if (auto cleared = candidate.clear(); !cleared)
    {
        runtime_failure = cleared;
    }
    return Status::success();
}
} // namespace

// Holding mm: maps the main stack down to `address` when that is in the room
// its limit leaves, and some more, so that a deep recursion does not fault on
// every page. As on Linux any access grows it, and it keeps stack_gap away
// from the mapping below. Returns the pages it added, 0 when the address is
// not the stack's; a refusal leaves the access to fail.
Result<usize> grow_stack(sched::ProcessResources& resources, uptr address)
{
    constexpr usize gap = stack_gap, batch = 16 * hw::page_size;
    const uptr begin = resources.stack_begin;
    if (address >= begin || address < stack_floor(resources))
    {
        return usize{0};
    }
    const auto& pages = resources.native_pages;
    const usize first = record_at(pages, begin);
    // A program may have unmapped or closed the end of its stack.
    if (first == pages.size() || pages[first].virtual_address != begin || !intended_access(pages[first]))
    {
        return usize{0};
    }
    uptr lowest = stack_floor(resources);
    if (first && pages[first - 1].virtual_address + hw::page_size + gap > lowest)
    {
        lowest = pages[first - 1].virtual_address + hw::page_size + gap;
    }
    for (usize i = 0; const auto* area = resources.memory.area(i); ++i)
    {
        if (area->base >= begin)
        {
            break;
        }
        if ((area->permissions & memory::page_unbacked) && area->base + area->length + gap > lowest)
        {
            lowest = area->base + area->length + gap;
        }
    }
    if (lowest >= begin)
    {
        return usize{0};
    }
    if (const auto area_end = module_mappings.occupied(&resources, lowest - gap, begin); area_end)
    {
        lowest = *area_end + gap > lowest ? *area_end + gap : lowest;
    }
    if (address < lowest)
    {
        return usize{0};
    }
    const bool locked = pages[first].locked;
    // The pages this access needs; more only while the limits leave room.
    uptr target = address & ~(hw::page_size - 1);
    const auto fits = [&](uptr from)
    {
        const usize added = (begin - from) / hw::page_size;
        return added <= Pages::capacity - pages.size() && (!locked || admits_locked_pages(resources, 0, 0, added))
               && resources.limits.admit(virtual_pages(resources) + added, hw::page_size).ok();
    };
    if (const uptr more = begin - lowest < batch ? lowest : begin - batch; more < target && fits(more))
    {
        target = more;
    }
    const usize size = begin - target;
    if (size / hw::page_size > Pages::capacity - pages.size()
        || (locked && !admits_locked_pages(resources, 0, 0, size / hw::page_size)))
    {
        return Status::no_memory("stack growth exceeds page limit");
    }
    if (auto status = resources.limits.admit(virtual_pages(resources) + size / hw::page_size, hw::page_size); !status)
    {
        return status;
    }
    auto retirement = PageRetirementReservation::reserve();
    if (!retirement)
    {
        return retirement.status();
    }
    StagedRange staged;
    if (auto status = staged.stage(size, intended_access(pages[first]), false, {}, 0, nullptr, 0); !status)
    {
        return status;
    }
    if (locked)
    {
        staged.lock_pages();
    }
    if (auto status = install_range(resources, staged, retirement.value(), target, size, first, 0); !status)
    {
        return status;
    }
    resources.stack_begin = target;
    return size / hw::page_size;
}

namespace
{
// Keep the old directory until every space and the store accept the shrink.
// Its retirement bytes track the aliases that still need to be returned.
struct ShmRevocation
{
    QuarantinedSpace* saved{};
    u32 space{}, translations{};

    // Revocation and rollback change neither the areas nor their intended access.
    Status exchange(sched::ProcessResources& resources)
    {
        check_translation_writer(resources, "named file revocation");
        auto& current = resources.native_pages;
        auto& candidate = saved->pages;
        if (auto status = hw::update_space(resources.native_space, current.view(), candidate.view()); !status)
        {
            return status;
        }
        // The outgoing directory owns the displaced aliases or placeholders.
        for (usize i = 0; i < candidate.size(); ++i)
        {
            current.retirement(i) = candidate.retirement(i);
            candidate.retirement(i) = 0;
        }
        current.swap(candidate);
        resources.mm.translations_changed();
        return {};
    }

    Status drop_aliases()
    {
        using Ownership = QuarantinedSpace::Ownership;
        for (usize i = 0; i < saved->pages.size(); ++i)
        {
            if (saved->ownership(i) == Ownership::pending)
            {
                if (auto status = shared_files.release_alias(*saved->pages.frame(i)); !status)
                {
                    return status;
                }
                saved->ownership(i) = Ownership::discharged;
            }
        }
        return {};
    }

    void rollback(sched::ProcessResources& resources)
    {
        // Never undo a sibling's intervening change. Faults can still reload
        // shared pages and recover the private copies in the current directory.
        if (space != resources.mm.space_sequence.load(std::memory_order_relaxed)
            || translations != resources.mm.translation_sequence.load(std::memory_order_relaxed))
        {
            return;
        }
        using Ownership = QuarantinedSpace::Ownership;
        auto& original = saved->pages;
        for (usize i = 0; i < original.size(); ++i)
        {
            if (saved->ownership(i) == Ownership::discharged)
            {
                if (!shared_files.retain_alias(*original.frame(i)))
                {
                    return;
                }
                saved->ownership(i) = Ownership::pending;
            }
        }
        // A backend refusal leaves the fault recovery path in place.
        static_cast<void>(exchange(resources));
    }

    void finish()
    {
        for (usize i = 0; i < saved->pages.size(); ++i)
        {
            // The live directory keeps the mapping reference.
            saved->pages[i].shm = 0;
        }
        publish_quarantine(*saved, {}, true, true);
        // A refused release stays in this slot for the housekeeping retry.
        static_cast<void>(finish_quarantine(*saved));
        unclaim_quarantine(*saved);
    }
};

Status revoke_shm(sched::ProcessResources& resources, u16 slot, usize first, ShmRevocation& change)
{
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    const auto& pages = resources.native_pages;
    auto selected = [&](const hw::PageMapping& page)
    { return (page.shm & shm_named) && !(page.shm & shm_revoked) && page.shm_slot == slot && page.shm_page >= first; };
    usize begin = 0;
    while (begin < pages.size() && !selected(pages[begin]))
    {
        ++begin;
    }
    if (begin == pages.size())
    {
        return {};
    }
    auto cloned = Pages::clone(pages, page_pool);
    if (!cloned)
    {
        return cloned.status();
    }
    auto* saved = reserve_quarantine();
    if (!saved)
    {
        return Status::no_memory("native range retirement bookkeeping is full");
    }
    saved->pages = std::move(cloned.value());
    saved->pinned_count = 0;
    auto& candidate = saved->pages;
    memory::PhysicalFrame frame{};
    Status status{};
    for (usize i = begin; status && i < pages.size(); ++i)
    {
        auto page = pages[i];
        if (!selected(page))
        {
            continue;
        }
        page.shm |= shm_revoked | intended_access(page);
        page.flags = page.copy_on_write = 0;
        if (!(page.shm & shm_shared))
        {
            page.shm |= shm_pending;
            candidate[i] = page;
            continue;
        }
        if (!frame.owner)
        {
            auto spare = page_pool.allocate_frame();
            if (!spare)
            {
                status = spare.status();
                break;
            }
            frame = spare.value();
            status = page_pool.mark_shared(frame, true);
        }
        else if (!(status = page_pool.retain_shared(frame)))
        {
            break;
        }
        page.physical_address = frame.address;
        if (auto replaced = candidate.replace(i, page, frame); !replaced)
        {
            static_cast<void>(page_pool.release_reference(frame));
            status = replaced;
            break;
        }
        saved->ownership(i) = QuarantinedSpace::Ownership::pending;
    }
    ShmRevocation staged{saved};
    if (status)
    {
        status = staged.exchange(resources);
    }
    if (!status)
    {
        staged.finish();
        return status;
    }
    change = {
        saved,
        resources.mm.space_sequence.load(std::memory_order_relaxed),
        resources.mm.translation_sequence.load(std::memory_order_relaxed)
    };
    return {};
}
} // namespace

Status resize_shm(SharedMemoryFiles& files, SharedFileHandle handle, usize size)
{
    const ShmGate::Guard mappings(shm_gate);
    if (!mappings.status())
    {
        return mappings.status();
    }
    auto info = files.info(handle);
    if (!info || !info.value().named || &files != &shared_files)
    {
        return Status::bad_descriptor("truncate requires a named shared file");
    }
    const usize first = size / hw::page_size + (size % hw::page_size != 0);
    if (first >= info.value().pages)
    {
        return files.resize(handle, size);
    }
    if (auto status = files.check_shrink_pins(handle, first); !status)
    {
        return status;
    }
    Status status{};
    for (auto* owner = shm_owners; status && owner; owner = owner->shm_next)
    {
        ShmRevocation change{};
        status = revoke_shm(*owner, handle.slot, first, change);
        if (change.saved)
        {
            owner->shm_rollback = change.saved;
            change.saved->saved_space = change.space;
            change.saved->saved_translations = change.translations;
        }
    }
    for (auto* owner = shm_owners; status && owner; owner = owner->shm_next)
    {
        if (auto* saved = static_cast<QuarantinedSpace*>(owner->shm_rollback))
        {
            status = ShmRevocation{saved}.drop_aliases();
        }
    }
    if (status)
    {
        status = files.resize(handle, size);
    }
    for (auto* owner = shm_owners; owner; owner = owner->shm_next)
    {
        ShmRevocation change{};
        if (auto* saved = static_cast<QuarantinedSpace*>(owner->shm_rollback))
        {
            change = {saved, saved->saved_space, saved->saved_translations};
            owner->shm_rollback = nullptr;
        }
        if (status || change.saved)
        {
            const sched::AddressSpaceGate::Hold hold(owner->mm);
            if (!status)
            {
                change.rollback(*owner);
            }
            else
            {
                // A private fault after regrowth must take a fresh snapshot.
                for (auto& page : owner->native_pages)
                {
                    if ((page.shm & shm_named) && page.shm_slot == handle.slot && page.shm_page >= first)
                    {
                        page.shm &= ~shm_pending;
                    }
                }
            }
        }
        if (change.saved)
        {
            change.finish();
        }
    }
    return status;
}

bool executable_address(sched::ProcessResources& caller, uptr address)
{
    auto& resources = caller.vm();
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    address &= ~(hw::page_size - 1);
    const auto& pages = resources.native_pages;
    const auto index = record_at(pages, address);
    if (index == pages.size() || pages[index].virtual_address != address)
    {
        return false;
    }
    const auto& page = pages[index];
    if (page.deferred)
    {
        return !page.guarded() && (intended_access(page) & hw::page_execute);
    }
    return ((page.shm & shm_revoked) ? page.shm & shm_access : page.flags) & hw::page_execute;
}

namespace
{
// Holding mm: the first revoked page that an access to [address, address +
// size) meets. The walk ends at the first page that is neither revoked nor
// readable (a copy stops there), so its cost is bounded by the mapped pages.
std::optional<uptr> revoked_page(const sched::ProcessResources& resources, uptr address, usize size)
{
    if (!size || address < hw::user_begin || address >= hw::user_end || size > hw::user_end - address)
    {
        return std::nullopt;
    }
    const auto& pages = resources.native_pages;
    const uptr limit = address + size;
    uptr page = address & ~(hw::page_size - 1);
    for (usize index = record_at(pages, page); page < limit; page += hw::page_size)
    {
        if (index < pages.size() && pages[index].virtual_address == page)
        {
            const auto& record = pages[index++];
            if (record.shm & shm_revoked)
            {
                return page;
            }
            if (record.guarded() || !(intended_access(record) & hw::page_read))
            {
                break;
            }
        }
        // A module's page has no record.
        else if (!hw::user_range(resources.native_space, page, 1))
        {
            break;
        }
    }
    return std::nullopt;
}

// Restores the revoked pages that an access to the range meets, up to the
// first that cannot come back. The caller does not hold mm. Returns how many
// came back.
usize restore_shm_range(sched::ProcessResources& resources, uptr address, usize size)
{
    usize restored = 0;
    for (const uptr limit = address + size; address < limit;)
    {
        std::optional<uptr> page;
        {
            const sched::AddressSpaceGate::Hold hold(resources.mm);
            page = revoked_page(resources, address, limit - address);
        }
        if (!page)
        {
            break;
        }
        const auto result = resolve_shm_fault(resources, *page);
        if (result != ModuleFaultResult::resolved && result != ModuleFaultResult::none)
        {
            break;
        }
        ++restored;
        address = *page + hw::page_size;
    }
    return restored;
}
} // namespace

usize hold_restored(
    std::optional<sched::AddressSpaceGate::Hold>& hold,
    sched::ProcessResources& caller,
    std::initializer_list<UserRange> ranges
)
{
    auto& resources = caller.vm();
    const bool nested = resources.mm.owned_by_current_cpu();
    usize restored = 0;
    for (usize pass = 0;; ++pass)
    {
        hold.emplace(resources.mm);
        if (nested || pass == uaccess::max_retries)
        {
            return restored;
        }
        const UserRange* revoked = nullptr;
        for (const auto& range : ranges)
        {
            if (!revoked && revoked_page(resources, range.address, range.size))
            {
                revoked = &range;
            }
        }
        if (!revoked)
        {
            return restored;
        }
        hold.reset();
        const usize count = restore_shm_range(resources, revoked->address, revoked->size);
        if (!count)
        {
            // The page lies past the end of the file: the access fails.
            hold.emplace(resources.mm);
            return restored;
        }
        restored += count;
    }
}

ModuleFaultResult resolve_shm_fault(sched::ProcessResources& caller, uptr address)
{
    auto& resources = caller.vm();
    using Fault = ModuleFaultResult;
    address &= ~(hw::page_size - 1);
    bool disk_fault{};
    auto& pages = resources.native_pages;
    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        const auto index = record_at(pages, address);
        if (index == pages.size() || pages[index].virtual_address != address)
        {
            return Fault::none;
        }
        if (!(pages[index].shm & shm_revoked))
        {
            if (pages[index].deferred & hw::page_execute)
            {
                return populate_batch(resources, index, pages.size()) ? Fault::resolved : Fault::segmentation;
            }
            return Fault::none;
        }
        disk_fault = ordinary(pages[index]);
    }
    const fs::mapped::Hold disk_hold(disk_fault);
    const ShmGate::Guard mappings(shm_gate);
    if (!mappings.status())
    {
        return Fault::bus_error;
    }
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    const auto index = record_at(pages, address);
    if (index == pages.size() || pages[index].virtual_address != address || !(pages[index].shm & shm_revoked))
    {
        return Fault::resolved;
    }
    const auto page = pages[index];
    const auto access = static_cast<u8>(page.shm & shm_access);
    if (!access)
    {
        return Fault::segmentation;
    }
    // Revocation kept the intended area and token. Only the leaf changes.
    const auto restore = [&](bool exclusive)
    {
        if (!owned_frame(pages, pages[index]))
        {
            return Fault::bus_error;
        }
        auto& copy = pages[index];
        copy.shm &= ~(shm_revoked | shm_pending | shm_access);
        settle_access(copy, access, exclusive);
        if (!pages.publish_slice(resources.native_space, index, {&page, 1}, {}))
        {
            return Fault::bus_error;
        }
        resources.mm.translations_changed();
        return Fault::resolved;
    };
    if (ordinary(page))
    {
        if (!disk_fault)
        {
            return Fault::resolved;
        }
        const auto& mapped = *disk::aliases[page.shm_slot].page;
        if (mapped.offset >= mapped.file->size)
        {
            return Fault::bus_error;
        }
        return restore(false);
    }
    const auto handle = shared_files.mapped_file(page.shm_slot);
    auto info = shared_files.info(handle);
    if (!info || page.shm_page >= info.value().pages)
    {
        return Fault::bus_error;
    }
    if (page.shm & shm_pending)
    {
        return restore(exclusive_frame(page_pool, page.physical_address));
    }
    // The file grew back. Take the new frame or a new private snapshot.
    const usize offset = static_cast<usize>(page.shm_page) * hw::page_size;
    auto retirement = PageRetirementReservation::reserve();
    StagedRange staged;
    if (!retirement
        || !staged.stage(hw::page_size, access, page.shm & shm_shared, handle, offset, nullptr, info.value().size)
        || !staged.name(handle, offset, page.shm & ~(shm_access | shm_revoked), info.value().size, access))
    {
        return Fault::bus_error;
    }
    if (page.locked)
    {
        staged.lock_pages();
    }
    if (!install_range(resources, staged, retirement.value(), address, hw::page_size, index, 1))
    {
        return Fault::bus_error;
    }
    return Fault::resolved;
}

namespace
{
constexpr usize small_reservation = 48;

// Construct only the inserted records. A complete undo image needs no
// preliminary clearing, and never includes the unused end of the buffer.
struct MappingScratch
{
    alignas(Mapping) std::byte storage[small_reservation * sizeof(Mapping)];

    std::span<Mapping> insert(usize count)
    {
#ifdef OK_PROCESS_COST_MODEL
        process_cost.initialized_records += count;
#endif
        return {::new (storage) Mapping[count], count};
    }

    std::span<const Mapping> save(const Pages& pages, usize first, usize count)
    {
        static_assert(std::is_trivially_copyable_v<Mapping>);
#ifdef OK_PROCESS_COST_MODEL
        process_cost.saved_records += count;
#endif
        return {
            static_cast<Mapping*>(__builtin_memcpy(storage, pages.begin() + first, count * sizeof(Mapping))),
            count
        };
    }
};

// A cold anonymous range has no aliases or frames to quarantine. Charge
// before publication and refund a removal only after the backend accepts.
Status edit_reservations(sched::ProcessResources& resources, usize first, uptr address, usize size, u8 mode)
{
    auto& pages = resources.native_pages;
    const usize count = size / hw::page_size;
    MappingScratch scratch;
    std::span<const Mapping> slice;
    const auto permissions = mode
                                 ? memory::page_user | (mode & 7)
                                       | ((mode & Mapping::demand_shared) ? static_cast<usize>(memory::page_shared) : 0)
                                 : 0;
    if (mode)
    {
        if (auto status = page_pool.reserve_user(count); !status)
        {
            return status;
        }
        auto records = scratch.insert(count);
        slice = records;
        for (usize i = 0; i < count; ++i)
        {
            auto& page = records[i];
            page.virtual_address = address + i * hw::page_size;
            page.flags = 0;
            page.deferred = mode;
            page.private_anonymous = mode & Mapping::demand_zero;
        }
    }
    else
    {
        slice = scratch.save(pages, first, count);
    }
    const auto status = resources.memory.edit_native(
        page_pool,
        address,
        address + size,
        permissions,
        [&]
        {
            return mode ? pages.splice_reservations(resources.native_space, first, {}, slice)
                        : pages.splice_reservations(resources.native_space, first, slice, {});
        }
    );
    if (mode ? !status : status.ok())
    {
        if (auto cancelled = page_pool.cancel_user(count); !cancelled)
        {
            runtime_failure = cancelled;
        }
    }
    if (status)
    {
        resources.mm.translations_changed();
    }
    return status;
}

Result<uptr> mmap_once(
    sched::ProcessResources& caller,
    uptr hint,
    usize length,
    uptr protection,
    uptr flags,
    uptr fd,
    uptr offset,
    fs::Node* source,
    usize file_size,
    SharedFileHandle shared_file,
    bool writable,
    std::span<const std::byte> archive,
    bool privileged,
    ipc::sysv::Attachment* attachment
)
{
    auto& resources = caller.vm();
    const MappedRetirement retired_files{resources};
    std::optional<ShmGate::Guard> mappings;
    bool sealed_readonly = false;
    if (shared_file)
    {
        auto info = shared_files.info(shared_file);
        if (!info)
        {
            return info.status();
        }
        sealed_readonly = (attachment && !writable) || (info.value().seals & SharedMemoryFiles::seal_future_write);
        if (info.value().named)
        {
            mappings.emplace(shm_gate);
            if (!mappings->status())
            {
                return mappings->status();
            }
            info = shared_files.info(shared_file);
            if (!info)
            {
                return info.status();
            }
            file_size = info.value().size;
            if (auto status = remember_shm(resources); !status)
            {
                return status;
            }
        }
    }
    const bool linux_process = resources.personality == Personality::linux;
    using Future = sched::ProcessResources::LockFuture;
    Future future{};
    bool locked = linux_process && (flags & linux_map_locked);
    if (locked)
    {
        flags = (flags & ~linux_map_locked) | posix::map_POPULATE;
    }
    const bool exclusive = linux_process && (flags & linux_map_fixed_noreplace);
    if (exclusive)
    {
        flags &= ~linux_map_fixed_noreplace;
    }
    const bool fixed = exclusive || (flags & posix::map_FIXED);
    const bool anonymous = flags & posix::map_ANONYMOUS;
    const bool shared = flags & posix::map_SHARED;
    const bool private_mapping = flags & posix::map_PRIVATE;
    if (shared == private_mapping
        || (flags
            & ~uptr(
                posix::map_FIXED | posix::map_ANONYMOUS | posix::map_PRIVATE | posix::map_SHARED | posix::map_POPULATE
            )))
    {
        return Status::invalid_argument("native mmap requires exactly one of MAP_PRIVATE and MAP_SHARED");
    }
    const bool disk_mapping = shared && !anonymous && !shared_file;
    const fs::mapped::Hold disk_hold(disk_mapping);
    if (disk_mapping && (!source || !source->page_cache()))
    {
        return Status::unsupported("shared file mappings require a coherent page cache");
    }
    if (anonymous)
    {
        if (static_cast<__INTPTR_TYPE__>(fd) != -1 || offset != 0 || source || shared_file)
        {
            return Status::invalid_argument("anonymous native mapping requires fd -1 and offset zero");
        }
    }
    else
    {
        if (static_cast<__INTPTR_TYPE__>(fd) < 0 || (!source && !shared_file))
        {
            return Status::bad_descriptor("file mapping requires a readable regular file");
        }
        if (offset % hw::page_size || offset > ~usize{0} - length)
        {
            return Status::invalid_argument("file mapping offset is unaligned or wraps");
        }
        if (mappings && length && (offset + length - 1) / hw::page_size > ~u32{0})
        {
            return Status::overflow("named mapping page index overflows");
        }
        // Memfds require every mapped page to exist.
        if (shared_file && !mappings
            && (offset > file_size
                || ((length + hw::page_size - 1) & ~(hw::page_size - 1))
                       > ((file_size - offset + hw::page_size - 1) & ~(hw::page_size - 1))))
        {
            return Status::invalid_argument("shared file mapping extends beyond the file's pages");
        }
        // For ordinary VFS snapshots a complete page beyond EOF cannot deliver
        // SIGBUS. Such pages are staged inaccessible (a touch faults, SIGSEGV
        // instead of Linux's SIGBUS) rather than silently exposing zero pages:
        // a dynamic loader reserves a library's whole span this way before it
        // maps each segment over it. A mapping must start inside the file.
        if (!mappings && !disk_mapping && offset >= file_size)
        {
            return Status::unsupported("private file mapping starts beyond EOF");
        }
    }
    auto rounded = native_page_length(length);
    if (!rounded)
    {
        return rounded.status();
    }
    auto page_flags = native_page_flags(
        protection,
        linux_process || (shared && (disk_mapping || static_cast<bool>(shared_file))),
        linux_process
    );
    if (!page_flags)
    {
        return page_flags.status();
    }
    if (disk_mapping && !writable && (protection & posix::prot_WRITE))
    {
        return Status::denied("writable shared mapping requires write authority");
    }
    if (shared && shared_file && (protection & posix::prot_WRITE))
    {
        if (!writable)
        {
            return Status::denied("writable shared mapping requires write authority");
        }
        if (auto status = shared_files.check_write(shared_file, 1); !status)
        {
            return status;
        }
    }
    const usize size = rounded.value();
    if (fixed && ((hint & (hw::page_size - 1)) || !valid_native_range(hint, size)))
    {
        return Status::invalid_argument("native fixed mapping range is invalid");
    }
    if (size / hw::page_size > Pages::capacity)
    {
        return Status::no_memory("native process page capacity exceeded");
    }
    if (disk_mapping && writable)
    {
        if (auto status = fs::mapped::provider->check_write(*source, offset, size); !status)
        {
            if ((protection & posix::prot_WRITE) || status.code() != StatusCode::unsupported)
            {
                return status;
            }
            // A read-only alias cannot gain unsupported writes through mprotect.
            writable = false;
        }
    }

    // Where the range goes and what it replaces, from the records as they are
    // now (the caller holds mm). Run read-only before staging, so a refusal
    // allocates nothing, and again under mm before the build.
    struct Plan
    {
        uptr address{};
        usize first{}, removed{}; // The records it replaces.
    };

    auto plan = [&]() -> Result<Plan>
    {
        if (resources.mm.dead)
        {
            return Status::no_process("native address space was torn down");
        }
        auto available = [&](uptr candidate_address)
        {
            if (!valid_native_range(candidate_address, size))
            {
                return false;
            }
            return !module_mappings.occupied(&resources, candidate_address, candidate_address + size)
                   && !occupied_range(resources, candidate_address, size);
        };
        uptr address = hint & ~(hw::page_size - 1);
        if (exclusive && !available(address))
        {
            return Status::already_exists("fixed mapping overlaps a mapping");
        }
        if (fixed && reserved_image_range(resources, address, size))
        {
            return Status::denied("kernel-provided user page is reserved");
        }
        if (!fixed && (hint == 0 || !available(address) || meets_stack(resources, address, size)))
        {
            // Keep ordinary allocations away from the conventional ELF base. A
            // hint remains optional: occupied/invalid hints use the same first fit.
            address = first_fit(resources, size);
            if (!address)
            {
                return Status::no_memory("native virtual address window exhausted");
            }
        }
        if (locked && !privileged)
        {
            if (!caller.limits.other[8].current)
            {
                return Status::permission("memory locking disabled");
            }
            if (!admits_locked_pages(caller, address, address + size, size / hw::page_size))
            {
                return Status::would_block("locked mapping exceeds RLIMIT_MEMLOCK");
            }
        }
        usize removed = 0;
        const usize first = record_at(resources.native_pages, address);
        for (usize index = first; index < resources.native_pages.size(); ++index)
        {
            const auto& page = resources.native_pages[index];
            if (page.virtual_address - address >= size)
            {
                break;
            }
            if (!owns_pool_page(resources.native_pages, page))
            {
                return Status::fault("native fixed mapping has no pool owner");
            }
            ++removed;
        }
        if (size / hw::page_size > Pages::capacity - (resources.native_pages.size() - removed))
        {
            return Status::no_memory("native process page capacity exceeded");
        }
        const auto replaced = removed + resources.memory.unbacked_bytes(address, address + size) / hw::page_size;
        if (auto status =
                caller.limits.admit(virtual_pages(resources) - replaced + size / hw::page_size, hw::page_size);
            !status)
        {
            return status;
        }
        return Plan{address, first, removed};
    };
    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        future = resources.lock_future;
        locked |= future != Future::none;
        if (future == Future::populate)
        {
            flags |= posix::map_POPULATE;
        }
        auto planned = plan();
        if (!planned)
        {
            return planned.status();
        }
        const auto& pages = resources.native_pages;
        // Runtime arenas reserve address space first, then commit small pieces.
        if (linux_process && !locked && anonymous && private_mapping && !protection && !planned.value().removed
            && size / hw::page_size > small_reservation)
        {
            const auto address = planned.value().address;
            if (auto status = resources.memory.edit_native(
                    page_pool,
                    address,
                    address + size,
                    memory::page_user | memory::page_unbacked,
                    [&] { return fixed ? remove_module_range(resources, address, address + size) : Status{}; }
                );
                !status)
            {
                return status;
            }
            resources.mm.translations_changed();
            return address;
        }
        if (!locked && anonymous && !(flags & posix::map_POPULATE) && !planned.value().removed
            && (!fixed
                || !module_mappings.occupied(&resources, planned.value().address, planned.value().address + size))
            && size / hw::page_size <= small_reservation && size / hw::page_size <= pages.reserved() - pages.size())
        {
            const auto mode = shared ? Mapping::demand_shared : Mapping::demand_zero;
            const auto address = planned.value().address;
            if (auto status =
                    edit_reservations(resources, planned.value().first, address, size, mode | page_flags.value());
                !status)
            {
                return status;
            }
            return address;
        }
    }
    auto retirement_result = PageRetirementReservation::reserve();
    if (!retirement_result)
    {
        return retirement_result.status();
    }
    auto retirement = std::move(retirement_result.value());
    // Stage before mm: the frames, the shared-file aliases and the file's
    // bytes (a provider read ranks below mm). Nothing here depends on where
    // the range lands.
    StagedRange staged;
    // The dynamic loader can map the same immutable text as exec. A
    // complete page past EOF keeps the ordinary snapshot's fault semantics.
    const bool immutable = private_mapping && source && !shared_file && archive.size() == file_size
                           && !(flags & posix::map_POPULATE) && !(page_flags.value() & hw::page_write)
                           && offset < file_size && size - hw::page_size < file_size - offset;
    if (auto status = anonymous && !(flags & posix::map_POPULATE) ? staged.defer(size, page_flags.value(), shared)
                      : immutable    ? staged.defer_file(size, page_flags.value(), archive.subspan(offset))
                      : disk_mapping ? staged.stage_file(resources, *source, size, offset, page_flags.value(), writable)
                                     : staged.stage(
                                           size,
                                           page_flags.value(),
                                           shared,
                                           shared_file,
                                           offset,
                                           source,
                                           file_size,
                                           mappings.has_value(),
                                           sealed_readonly,
                                           attachment,
                                           flags & posix::map_POPULATE
                                       );
        !status)
    {
        return status;
    }
    if (mappings)
    {
        const u8 attributes = shm_named | (shared ? shm_shared : 0) | (shared && !writable ? shm_readonly : 0);
        if (auto status = staged.name(shared_file, offset, attributes, file_size, page_flags.value()); !status)
        {
            return status;
        }
    }
    // Build from the records as they are now: a sibling's munmap, mmap or
    // copy-on-write resolution meanwhile is part of this candidate.
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (future != resources.lock_future)
    {
        return Status::would_block("memory locking changed while staging");
    }
    auto planned = plan();
    if (!planned)
    {
        return planned.status();
    }
    const uptr address = planned.value().address;
    const usize first = planned.value().first, removed_count = planned.value().removed;
    if (locked)
    {
        staged.lock_pages();
    }
    // MAP_FIXED replaces module file mappings in the range as well.
    if (auto status = install_range(resources, staged, retirement, address, size, first, removed_count, fixed); !status)
    {
        return status;
    }
    if (fixed)
    {
        sysv_unmap(resources, address, size);
    }
    if (attachment)
    {
        sysv_mapped(resources, *attachment, address);
    }
    return address;
}
} // namespace

Result<uptr> native_mmap(
    sched::ProcessResources& caller,
    uptr hint,
    usize length,
    uptr protection,
    uptr flags,
    uptr fd,
    uptr offset,
    fs::Node* source,
    usize file_size,
    SharedFileHandle shared_file,
    bool writable,
    std::span<const std::byte> archive,
    bool privileged,
    ipc::sysv::Attachment* attachment
)
{
    return retry_after_reclaim(
        caller,
        [&]
        {
            return mmap_once(
                caller,
                hint,
                length,
                protection,
                flags,
                fd,
                offset,
                source,
                file_size,
                shared_file,
                writable,
                archive,
                privileged,
                attachment
            );
        }
    );
}

namespace
{
// Small private protections need neither a temporary mapping directory
// nor a pool lookup per page. Keep the exact tokens in place.
constexpr usize small_protection = small_reservation;

Status protect_private(sched::ProcessResources& resources, usize first, usize count, u8 flags)
{
    auto& pages = resources.native_pages;
    MappingScratch scratch;
    std::array<u8, small_protection> exclusive{};
    if (!pages.exact_frames())
    {
        return Status::fault("private protection lost frame authority");
    }
    for (usize i = 0; i < count;)
    {
        if (pages[first + i].reservation())
        {
            ++i;
            continue;
        }
        const usize start = i;
        do
        {
            const auto& page = pages[first + i];
            if (page.deferred || !page.physical_address || page.physical_address != pages.frame(first + i)->address)
            {
                return Status::fault("private protection lost its frame");
            }
            ++i;
        } while (i < count && !pages[first + i].deferred);
        if (auto status =
                page_pool.inspect_private({pages.frame(first + start), i - start}, std::span{exclusive}.subspan(start));
            !status)
        {
            return status;
        }
    }
    const uptr address = pages[first].virtual_address;
    auto status = resources.memory.edit_native(
        page_pool,
        address,
        address + count * hw::page_size,
        memory::page_user | flags,
        [&]
        {
            auto saved = scratch.save(pages, first, count);
            for (usize i = 0; i < count; ++i)
            {
                auto& page = pages[first + i];
                if (page.deferred)
                {
                    page.deferred = (page.deferred & ~7) | flags;
                }
                else
                {
                    settle_access(page, flags, exclusive[i]);
                }
            }
            return pages.publish_slice(resources.native_space, first, saved, {});
        }
    );
    if (status)
    {
        resources.mm.translations_changed();
    }
    return status;
}

// Gives the records [first, last), which are those of [address, address +
// size), the access `flags`. The caller holds mm. A refusal changes nothing.
Status protect_native_pages(
    sched::ProcessResources& resources,
    uptr address,
    usize size,
    usize first,
    usize last,
    u8 flags,
    usize missing
)
{
    Pages candidate, saved;
    const auto& live = resources.native_pages;
    if (auto status = candidate.reserve(page_pool, missing ? live.size() + missing : last - first, true); !status)
    {
        return status;
    }
    if (missing)
    {
        if (auto status = candidate.append(live, 0, first); !status)
        {
            return status;
        }
        usize index = first;
        for (uptr at = address; at < address + size; at += hw::page_size)
        {
            smp::rcu_checkpoint();
            if (index < last && live[index].virtual_address == at)
            {
                if (auto status = candidate.append(live, index, index + 1); !status)
                {
                    return status;
                }
                ++index;
                continue;
            }
            Mapping page{at, 0, 0};
            page.private_anonymous = true;
            page.deferred = Mapping::demand_zero;
            if (auto status = candidate.push_back(page, {}); !status)
            {
                return status;
            }
        }
        if (auto status = candidate.append(live, last, live.size()); !status)
        {
            return status;
        }
    }
    else if (auto status = candidate.append(live, first, last); !status)
    {
        return status;
    }
    for (usize i = 0; i < last - first + missing; ++i)
    {
        auto& page = candidate[(missing ? first : 0) + i];
        smp::rcu_checkpoint();
        if (page.deferred)
        {
            page.deferred = (page.deferred & ~7) | flags;
            continue;
        }
        if (page.shm & shm_revoked)
        {
            page.shm = (page.shm & ~shm_access) | flags;
            continue;
        }
        settle_access(page, flags, !page.image && !ordinary(page) && exclusive_frame(page_pool, page.physical_address));
    }
    if (missing)
    {
        if (auto status = page_pool.reserve_user(missing); !status)
        {
            return status;
        }
        auto status = replace_native_pages(resources, candidate, address, address + size);
        if (!status)
        {
            if (auto cancelled = page_pool.cancel_user(missing); !cancelled)
            {
                runtime_failure = cancelled;
            }
        }
        return status;
    }
    return edit_range(resources, first, last - first, address, address + size, candidate, saved);
}
} // namespace

namespace
{
// Give PROT_NONE arenas records without granting access.
Status record_unbacked(sched::ProcessResources& resources, uptr base, uptr end)
{
    auto& pages = resources.native_pages;
    for (usize i = 0; const auto* area = resources.memory.area(i);)
    {
        const auto limit = area->base + area->length;
        if (area->base >= end)
        {
            break;
        }
        if (!(area->permissions & memory::page_unbacked) || limit <= base)
        {
            ++i;
            continue;
        }
        const auto from = area->base < base ? base : area->base;
        const auto bytes = (limit > end ? end : limit) - from;
        const auto at = record_at(pages, from);
        if (auto status = protect_native_pages(resources, from, bytes, at, at, 0, bytes / hw::page_size); !status)
        {
            return status;
        }
        // Rebuilding the area list can coalesce adjacent ranges.
        i = 0;
    }
    return {};
}

// Charging and publication share the mm gate. A failed population may
// leave pages resident but never publishes part of the requested lock.
Status lock_range(
    sched::ProcessResources& caller,
    uptr base,
    uptr end,
    bool lock,
    bool privileged,
    bool on_fault,
    bool all
)
{
    auto& resources = caller.vm();
    auto& pages = resources.native_pages;
    const usize holes = resources.memory.unbacked_bytes(base, end) / hw::page_size;
    const usize first = record_at(pages, base);
    const usize count = record_at(pages, end) - first + holes;
    if ((!all && count != (end - base) / hw::page_size) || (all && lock && module_mappings.areas_of(&resources)))
    {
        return Status::no_memory("missing lock range");
    }
    if (!lock)
    {
        for (usize i = first; i < first + count - holes; ++i)
        {
            pages[i].locked = false;
        }
        return {};
    }
    if (holes > Pages::capacity - pages.size() || (!privileged && !admits_locked_pages(caller, base, end, count)))
    {
        return Status::no_memory("locked memory limit exceeded");
    }
    if (holes)
    {
        if (auto status = record_unbacked(resources, base, end); !status)
        {
            return status;
        }
    }
    for (usize i = first; i < first + count; ++i)
    {
        if (pages[i].guarded())
        {
            return Status::invalid_argument("guarded mapping cannot be locked");
        }
        if (pages[i].shm & shm_revoked)
        {
            return Status::no_memory("cannot lock a page past EOF");
        }
        if (pages[i].deferred && (!on_fault || pages[i].packed()))
        {
            if (auto status = populate_batch(resources, i, first + count); !status)
            {
                return status.status();
            }
        }
#ifdef OK_MEMORY_PRESSURE
        if (pages[i].sampled_access)
        {
            if (auto status = restore_sample(resources, i); !status)
            {
                return status;
            }
        }
#endif
    }
    for (usize i = first; i < first + count; ++i)
    {
        pages[i].locked = true;
    }
    return {};
}
} // namespace

Status native_mlock(
    sched::ProcessResources& caller,
    uptr address,
    usize length,
    bool lock,
    bool privileged,
    bool on_fault
)
{
    auto& resources = caller.vm();
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (lock && !privileged && !caller.limits.other[8].current)
    {
        return Status::permission("memory locking disabled");
    }
    if (!length)
    {
        return {};
    }
    if (length > ~uptr{0} - address)
    {
        return Status::invalid_argument("lock range wraps");
    }
    if (resources.mm.dead || address < hw::user_begin || address >= hw::user_end || length > hw::user_end - address)
    {
        return Status::no_memory("invalid lock range");
    }
    const uptr base = address & ~uptr{hw::page_size - 1};
    const uptr end = (address + length + hw::page_size - 1) & ~uptr{hw::page_size - 1};
    return lock_range(caller, base, end, lock, privileged, on_fault, false);
}

Status native_mlockall(sched::ProcessResources& caller, u32 flags, bool privileged)
{
    using Future = sched::ProcessResources::LockFuture;
    auto& resources = caller.vm();
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("address space retired");
    }
    if (flags && !privileged && !caller.limits.other[8].current)
    {
        return Status::permission("memory locking disabled");
    }
    if (!flags || (flags & 1))
    {
        if (auto status = lock_range(caller, hw::user_begin, hw::user_end, flags != 0, privileged, flags & 4, true);
            !status)
        {
            return status;
        }
    }
    resources.lock_future = !(flags & 2) ? Future::none : flags & 4 ? Future::on_fault : Future::populate;
    return {};
}

Status native_madvise(sched::ProcessResources& caller, uptr address, usize length, u32 advice)
{
    auto& resources = caller.vm();
    // THP, dump and reclaim preferences do not require a change to the PTEs.
    const bool hint = advice <= 3 || (advice >= 14 && advice <= 17) || advice == 20 || advice == 21;
    const bool install_guard = advice == 102, remove_guard = advice == 103;
    if (address % hw::page_size || (!hint && advice != 4 && advice != 8 && !install_guard && !remove_guard)
        || length > ~usize{0} - (hw::page_size - 1) || address + length < address)
    {
        return Status::invalid_argument("invalid memory advice");
    }
    if (!length)
    {
        return {};
    }
    const usize size = (length + hw::page_size - 1) & ~(hw::page_size - 1);
    if (!valid_native_range(address, size))
    {
        return Status::no_memory("unmapped advice range");
    }
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("address space retired");
    }
    auto& pages = resources.native_pages;
    const usize first = record_at(pages, address);
    usize last = record_at(pages, address + size);
    if ((last - first) * hw::page_size + resources.memory.unbacked_bytes(address, address + size) != size)
    {
        return Status::no_memory("unmapped advice range");
    }
    if (hint)
    {
        return {};
    }
    for (usize i = first; i < last; ++i)
    {
        if (pages[i].locked)
        {
            return Status::invalid_argument("locked mapping cannot be discarded");
        }
        if (!pages[i].private_anonymous)
        {
            return advice == 8 || install_guard || remove_guard
                       ? Status::invalid_argument("advice requires private anonymous memory")
                       : Status::unsupported("mapping cannot be discarded");
        }
    }
    if (remove_guard)
    {
        for (usize i = first; i < last; ++i)
        {
            if (pages[i].guarded())
            {
                pages[i].deferred = Mapping::demand_zero | intended_access(pages[i]);
            }
        }
        return {};
    }
    if (install_guard && last - first < size / hw::page_size)
    {
        if (auto status = record_unbacked(resources, address, address + size); !status)
        {
            return status;
        }
        last = first + size / hw::page_size;
    }
    // FREE permits immediate reclaim. Leave uncommitted parts of an arena sparse.
    for (usize start = first; start < last;)
    {
        const uptr base = pages[start].virtual_address;
        usize end = start;
        bool resident = false;
        while (end < last && pages[end].virtual_address == base + (end - start) * hw::page_size)
        {
            resident |= !pages[end].deferred || pages[end].packed();
            ++end;
        }
        if (resident)
        {
            auto retirement = PageRetirementReservation::reserve();
            if (!retirement)
            {
                return retirement.status();
            }
            StagedRange fresh;
            if (auto status = fresh.discard_private(pages, start, end - start, install_guard); !status)
            {
                return status;
            }
            if (auto status = install_range(
                    resources,
                    fresh,
                    retirement.value(),
                    base,
                    (end - start) * hw::page_size,
                    start,
                    end - start
                );
                !status)
            {
                return status;
            }
        }
        else if (install_guard)
        {
            for (usize i = start; i < end; ++i)
            {
                pages[i].deferred = Mapping::demand_guard | intended_access(pages[i]);
            }
        }
        start = end;
    }
    return {};
}

Status native_mprotect(sched::ProcessResources& caller, uptr address, usize length, uptr protection)
{
    auto& resources = caller.vm();
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("native address space was torn down");
    }
    auto rounded = native_page_length(length);
    if (!rounded)
    {
        return rounded.status();
    }
    if (!valid_native_range(address, rounded.value()))
    {
        return Status::invalid_argument("native protection range is invalid");
    }
    if (reserved_image_range(resources, address, rounded.value()))
    {
        return Status::denied("kernel-provided user page is reserved");
    }
    auto flags =
        native_page_flags(protection, protection == posix::prot_WRITE, resources.personality == Personality::linux);
    if (!flags)
    {
        return flags.status();
    }
    // Module file mappings in the range take the access whole (a range that
    // cuts one is refused) and lose their translations.
    const auto module_range =
        module_mappings.admit_protection(&resources, address, address + rounded.value(), flags.value());
    if (!module_range)
    {
        return module_range.status();
    }
    const usize module_pages = module_range.value();
    if (module_pages && protection == posix::prot_WRITE)
    {
        return Status::unsupported("module file mappings take none, read, read/write or read/execute");
    }
    // Complete authority/protection admission before staging any changed page
    // list or hardware table. A refusal preserves the entire original range.
    usize admitted = module_pages;
    const usize first = record_at(resources.native_pages, address);
    const usize last = record_at(resources.native_pages, address + rounded.value());
    const usize count = last - first;
    if (!module_pages && protection != posix::prot_WRITE && count <= small_protection
        && count == rounded.value() / hw::page_size)
    {
        usize i = first;
        for (; i < last; ++i)
        {
            const auto& page = resources.native_pages[i];
            if (!page.private_anonymous || page.shm || page.image)
            {
                break;
            }
        }
        if (i == last)
        {
            return protect_private(resources, first, count, flags.value());
        }
    }
    for (usize index = first; index < last; ++index)
    {
        smp::rcu_checkpoint();
        const auto& page = resources.native_pages[index];
        if (((page.shm & shm_readonly) || page.sealed_readonly) && (protection & posix::prot_WRITE))
        {
            return Status::denied("read-only shared mapping cannot gain write access");
        }
        if (page.reservation())
        {
            if (protection == posix::prot_WRITE)
            {
                return Status::unsupported("write-only requests require the sealed shared-file adapter");
            }
            ++admitted;
            continue;
        }
        const auto* frame = owned_frame(resources.native_pages, page);
        if (!frame)
        {
            return Status::fault("native protection lost exact frame authority");
        }
        const bool shared_file = page_pool.file_location(*frame).has_value();
        if (protection == posix::prot_WRITE && !shared_file && !(page.shm & shm_shared))
        {
            return Status::unsupported("write-only requests require the sealed shared-file adapter");
        }
        if ((protection & posix::prot_WRITE) && shared_file)
        {
            if (auto status = shared_files.check_mapping_write(*frame); !status)
            {
                return status;
            }
        }
        ++admitted;
    }
    const usize missing = resources.memory.unbacked_bytes(address, address + rounded.value()) / hw::page_size;
    if (admitted + missing != rounded.value() / hw::page_size || (missing && module_pages))
    {
        return Status::no_memory("native protection range contains unmapped pages");
    }
    if (missing && !count && !flags.value())
    {
        return {};
    }
    // The native pages first: that can still run out of memory. Nothing of the
    // module part can fail once admitted, for its areas change only under mm.
    if (first != last || missing)
    {
        if (auto status =
                protect_native_pages(resources, address, rounded.value(), first, last, flags.value(), missing);
            !status)
        {
            return status;
        }
    }
    if (module_pages)
    {
        ModuleMappings::Pending pending;
        auto protected_areas =
            module_mappings.protect(&resources, address, address + rounded.value(), flags.value(), pending);
        if (auto status = pending.run(module_mappings); !status)
        {
            runtime_failure = status;
        }
        return protected_areas ? Status::success() : protected_areas.status();
    }
    return Status::success();
}

namespace
{
// Removes the native pages of [address, address + size). The caller holds mm.
// A refusal changes nothing.
Status unmap_native_pages(sched::ProcessResources& resources, uptr address, usize size)
{
    const auto& pages = resources.native_pages;
    const usize first = record_at(pages, address);
    const usize last = record_at(pages, address + size);
    const usize removed = last - first;
    if (!removed)
    {
        if (resources.memory.unbacked_bytes(address, address + size))
        {
            if (auto status =
                    resources.memory.edit_native(page_pool, address, address + size, 0, [] { return Status{}; });
                !status)
            {
                return status;
            }
            resources.mm.translations_changed();
        }
        return Status::success();
    }
    if (removed <= small_reservation && removed == size / hw::page_size)
    {
        usize i = first;
        while (i < last && pages[i].reservation() && !pages[i].packed() && !cold_segment(pages[i]))
        {
            ++i;
        }
        if (i == last)
        {
            return edit_reservations(resources, first, address, size, 0);
        }
    }
    if (auto status = validate_page_range(pages, first, last, false, nullptr); !status)
    {
        return status;
    }
    auto retirement_result = PageRetirementReservation::reserve();
    if (!retirement_result)
    {
        return retirement_result.status();
    }
    auto retirement = std::move(retirement_result.value());
    Pages candidate;
    if (auto status = edit_range(resources, first, removed, address, address + size, {}, candidate); !status)
    {
        return status;
    }
    // No CPU reaches the removed frames any more.
    if (auto status = retirement.release_validated(candidate); !status)
    {
        runtime_failure = status;
    }
    return Status::success();
}

// Removes all of [address, address + size). The caller holds mm. The native
// pages go first, for that can run out of memory. A module area can only refuse
// to be split, and a range that splits one lies inside it: there are no native
// pages then. So a refusal changes nothing.
Status unmap_range(sched::ProcessResources& resources, uptr address, usize size)
{
    if (auto status = unmap_native_pages(resources, address, size); !status)
    {
        return status;
    }
    sysv_unmap(resources, address, size);
    // Trimmed, split or closed.
    return remove_module_range(resources, address, address + size);
}
} // namespace

i64 sysv_detach(sched::ProcessResources& caller, uptr address)
{
    auto& resources = caller.vm();
    const MappedRetirement retired_files{resources};
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead || !address || address % hw::page_size)
    {
        return -22;
    }
    const ipc::sysv::Attachment* saved{};
    usize pages{};
    {
        auto& service = ipc::sysv::objects;
        const ipc::sysv::Service::Lock::Guard guard(service.lock);
        for (const auto& m : service.mappings)
        {
            if (m.space == &resources && m.base == address)
            {
                saved = &m;
                pages = service.segments.find(m.id)->pages();
                if (m.mapped(0))
                {
                    break;
                }
            }
        }
    }
    if (!saved)
    {
        return -22;
    }
    // Keep replacements in holes punched by munmap or MAP_FIXED.
    // mm excludes changes until the final run releases this slot.
    for (usize i = 0; i < pages;)
    {
        if (!saved->mapped(i))
        {
            ++i;
            continue;
        }
        const auto first = i;
        while (i < pages && saved->mapped(i))
        {
            ++i;
        }
        usize next = i;
        while (next < pages && !saved->mapped(next))
        {
            ++next;
        }
        if (auto status = unmap_range(resources, address + first * hw::page_size, (i - first) * hw::page_size); !status)
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
        i = next;
    }
    return 0;
}

#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
// The backend closed the user window and spilled FP. Only the pinned
// caller can change this directory's membership. Provider faults, reclaim,
// stack expansion and a refused update need the regular fault path.
bool RepeatContext::repeat_private_fault(const hw::Trap& trap)
{
    auto& resources = slot.process->resources();
    if (resources.vfork_memory)
    {
        return false;
    }
    auto result = fault_once(resources, trap, 0, nullptr, true);
    // A fatal retirement failure may follow a committed remap. Leave
    // through the outer capture without trying to resolve that fault again.
    return !runtime_failure || (result && result.value());
}

// No fixed replacement, module callback or device access on a pinned
// return. Keep all admission, charging and publication in the VM calls.
std::optional<i64> RepeatContext::repeat_mapping(lu::Operation op)
{
    using O = lu::Operation;
    auto& process = *slot.process;
    auto& resources = process.resources();
    const auto a = hw::syscall(frame).arguments;
    if (resources.vfork_memory || !a[1] || a[1] > small_reservation * hw::page_size || a[1] % hw::page_size)
    {
        return {};
    }
    if (op == O::mmap)
    {
        const auto flags = linux_bootstrap::mmap_flags<lu::configured_native_profile()>(a[3]);
        if (a[0] || a[5] || flags != (posix::map_PRIVATE | posix::map_ANONYMOUS))
        {
            return {};
        }
        const bool privileged = !process.credential_word(sched::ProcessControlBlock::CredentialWord::euid);
        auto mapped = native_mmap(resources, 0, a[1], a[2], flags, ~uptr{0}, 0, nullptr, 0, {}, true, {}, privileged);
        return mapped ? static_cast<i64>(mapped.value()) : error(mapped.status());
    }
    if (!valid_native_range(a[0], a[1]) || (op == O::mprotect && a[2] != 1 && a[2] != 3))
    {
        return {};
    }
    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        const auto& pages = resources.native_pages;
        const auto first = record_at(pages, a[0]);
        const usize count = a[1] / hw::page_size;
        if (count > pages.size() - first)
        {
            return {};
        }
        for (usize i = 0; i < count; ++i)
        {
            const auto& page = pages[first + i];
            const bool anonymous = page.private_anonymous && !page.shm;
            const bool named = op == O::munmap && count == 1 && page.shm == (shm_named | shm_shared);
            if (page.virtual_address != a[0] + i * hw::page_size || (!anonymous && !named) || page.image)
            {
                return {};
            }
        }
    }
    return error(op == O::munmap ? native_munmap(resources, a[0], a[1]) : native_mprotect(resources, a[0], a[1], a[2]));
}
#endif

Status native_munmap(sched::ProcessResources& caller, uptr address, usize length)
{
    auto& resources = caller.vm();
    const MappedRetirement retired_files{resources};
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("native address space was torn down");
    }
    auto rounded = native_page_length(length);
    if (!rounded)
    {
        return rounded.status();
    }
    if (!valid_native_range(address, rounded.value()))
    {
        return Status::invalid_argument("native unmap range is invalid");
    }
    if (reserved_image_range(resources, address, rounded.value()))
    {
        return Status::denied("kernel-provided user page is reserved");
    }
    return unmap_range(resources, address, rounded.value());
}

// A module file mapping (module-files.md row 15): an area, never records, so
// no frame is staged and the memory account charges nothing. MAP_FIXED takes a
// slot for the new area before it unmaps the range: a fault may keep the old
// area's slot after its removal.
Result<uptr> native_mmap_module(
    sched::ProcessResources& caller,
    uptr hint,
    usize size,
    bool fixed,
    ModuleFile* file,
    void* object,
    u64 first_page,
    u8 flags,
    bool read_only,
    u32 uid,
    bool service_picture,
    bool exclusive
)
{
    auto& resources = caller.vm();
    if (!size || (size & (hw::page_size - 1)))
    {
        return Status::invalid_argument("module file mapping length is invalid");
    }
    if (fixed || exclusive)
    {
        if ((hint & (hw::page_size - 1)) || !valid_native_range(hint, size))
        {
            return Status::invalid_argument("native fixed mapping range is invalid");
        }
        if (reserved_image_range(resources, hint, size))
        {
            return Status::denied("kernel-provided user page is reserved");
        }
    }
    const MappedRetirement retired_files{resources};
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("native address space was torn down");
    }
    if (exclusive && (module_mappings.occupied(&resources, hint, hint + size) || occupied_range(resources, hint, size)))
    {
        return Status::already_exists("exclusive module mapping overlaps a mapping");
    }
    if (resources.lock_future != sched::ProcessResources::LockFuture::none)
    {
        return Status::would_block("module faults cannot guarantee locked pages");
    }
    // Only compositor views of the kernel window node are permanently read-only.
    static_assert(module_mapping_compositor_reserve >= OK_WINDOW_MAX_DESKTOP_WINDOWS);
    const bool window = file->major == fs::window_major && file->minor == fs::window_minor;
    const bool compositor = window && read_only;
    service_picture = window && !read_only && service_picture;
    if (fixed && !exclusive)
    {
        const auto slot = module_mappings.reserve(&resources, hint, hint + size, uid, compositor, service_picture);
        if (!slot)
        {
            return slot.status();
        }
        if (auto status = unmap_range(resources, hint, size); !status)
        {
            module_mappings.cancel(slot.value());
            return status;
        }
        module_mappings.fill(slot.value(), hint, size / hw::page_size, file, object, first_page, flags, read_only);
        return hint;
    }
    auto available = [&](uptr candidate)
    {
        if (!valid_native_range(candidate, size) || reserved_image_range(resources, candidate, size))
        {
            return false;
        }
        return !module_mappings.occupied(&resources, candidate, candidate + size)
               && !occupied_range(resources, candidate, size);
    };
    uptr address = hint & ~(hw::page_size - 1);
    if (!exclusive && (hint == 0 || !available(address) || meets_stack(resources, address, size)))
    {
        address = first_fit(resources, size);
        if (!address || !available(address))
        {
            return Status::no_memory("native virtual address window exhausted");
        }
    }
    auto added = module_mappings.add(
        &resources,
        address,
        size / hw::page_size,
        file,
        object,
        first_page,
        flags,
        read_only,
        uid,
        compositor,
        service_picture
    );
    if (!added)
    {
        return added.status();
    }
    return address;
}

// mremap (MREMAP_MAYMOVE): a shrink unmaps the tail; a growth needs every
// page of the old range mapped and of one kind -- private or shared
// anonymous memory, or consecutive pages of one shared file -- and stages
// the added pages like mmap (fresh zeroed frames, or the file's next pages
// as aliases). The range grows in place when the pages after it are free,
// else (with may_move) the same frames move to the first free range that
// fits and the added pages follow them: the records change their virtual
// addresses, no byte is copied and no frame changes owner.
Result<uptr> native_mremap(
    sched::ProcessResources& caller,
    uptr address,
    usize old_length,
    usize new_length,
    bool may_move,
    bool privileged
)
{
    auto& resources = caller.vm();
    if (address & (hw::page_size - 1))
    {
        return Status::invalid_argument("mremap address is unaligned");
    }
    auto old_rounded = native_page_length(old_length);
    auto new_rounded = native_page_length(new_length);
    if (!old_rounded || !new_rounded)
    {
        return Status::invalid_argument("mremap length is invalid");
    }
    const usize old_size = old_rounded.value(), new_size = new_rounded.value();
    if (!valid_native_range(address, old_size))
    {
        return Status::fault("mremap range is outside the user window");
    }
    if (reserved_image_range(resources, address, old_size))
    {
        return Status::denied("kernel-provided user page is reserved");
    }
    if (new_size <= old_size)
    {
        const MappedRetirement retired_files{resources};
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        if (resources.mm.dead)
        {
            return Status::no_process("native address space was torn down");
        }
        // Even a no-op remap needs an existing mapping at the start.
        if (!occupied_range(resources, address, hw::page_size)
            && !module_mappings.occupied(&resources, address, address + hw::page_size))
        {
            return Status::fault("mremap starts in a hole");
        }
        if (new_size < old_size)
        {
            if (auto status = unmap_range(resources, address + new_size, old_size - new_size); !status)
            {
                return status;
            }
        }
        return address;
    }
    const usize added = new_size - old_size;

    // What the old range is, from the records now (mm held for the read).
    struct Kind
    {
        bool shared_anonymous{}, sealed_readonly{}, locked{};
        SharedFileHandle file{};
        usize next_page{}, file_size{};
        u8 flags{};
    } kind{};

    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        if (resources.mm.dead)
        {
            return Status::no_process("native address space was torn down");
        }
        {
            auto& service = ipc::sysv::objects;
            const ipc::sysv::Service::Lock::Guard guard(service.lock);
            for (const auto& m : service.mappings)
            {
                if (m.space == &resources)
                {
                    const auto count = service.segments.find(m.id)->pages();
                    for (usize i = 0; i < count; ++i)
                    {
                        if (m.mapped(i) && m.base + i * hw::page_size - address < old_size)
                        {
                            return Status::unsupported("cannot extend a System V attachment");
                        }
                    }
                }
            }
        }
        const usize begin = record_at(resources.native_pages, address);
        const hw::PageMapping* last = nullptr;
        bool first = true, file_backed = false;
        usize base_page = 0;
        for (usize offset = 0; offset < old_size; offset += hw::page_size)
        {
            const usize index = begin + offset / hw::page_size;
            if (index >= resources.native_pages.size()
                || resources.native_pages[index].virtual_address != address + offset)
            {
                return Status::fault("mremap range is not mapped");
            }
            const auto* page = &resources.native_pages[index];
            const auto* frame =
                page->reservation() ? resources.native_pages.frame(index) : owned_frame(resources.native_pages, *page);
            if (!frame)
            {
                return Status::fault("mremap page lost exact frame authority");
            }
            if (page->shm)
            {
                return Status::unsupported("mremap cannot extend a named or ordinary file mapping");
            }
            kind.sealed_readonly |= page->sealed_readonly;
            auto located = shared_files.file_page(*frame);
            if (first)
            {
                file_backed = static_cast<bool>(located);
                if (located)
                {
                    kind.file = located.value().handle;
                    kind.file_size = located.value().size;
                    base_page = located.value().page;
                }
                kind.shared_anonymous = !located && shared_pool_page(resources.native_pages, *page);
                first = false;
            }
            else if (
                file_backed != static_cast<bool>(located)
                || (located
                    && (located.value().handle != kind.file
                        || located.value().page != base_page + offset / hw::page_size))
                || (!located && kind.shared_anonymous != shared_pool_page(resources.native_pages, *page))
            )
            {
                return Status::fault("mremap range spans more than one mapping");
            }
            last = page;
        }
        kind.flags = intended_access(*last);
        kind.locked = last->locked;
        kind.next_page = base_page + old_size / hw::page_size;
    }
    if (kind.file
        && (kind.next_page + added / hw::page_size) * hw::page_size
               > ((kind.file_size + hw::page_size - 1) & ~(hw::page_size - 1)))
    {
        return Status::invalid_argument("mremap would map pages beyond the end of the file");
    }
    // Where it goes (as native_mmap's plan): in place, else the first fit.
    auto plan = [&]() -> Result<uptr>
    {
        if (resources.mm.dead)
        {
            return Status::no_process("native address space was torn down");
        }
        const auto tail = record_at(resources.native_pages, address + old_size - hw::page_size);
        if (tail == resources.native_pages.size()
            || resources.native_pages[tail].virtual_address != address + old_size - hw::page_size
            || resources.native_pages[tail].locked != kind.locked)
        {
            return Status::fault("mremap tail changed while staging");
        }
        if (kind.locked && !privileged && !admits_locked_pages(caller, 0, 0, added / hw::page_size))
        {
            return Status::would_block("locked extension exceeds RLIMIT_MEMLOCK");
        }
        // The old range stays where it is until the move, so a new place never
        // overlaps it.
        auto free_range = [&](uptr candidate_address, usize size)
        {
            return valid_native_range(candidate_address, size)
                   && !reserved_image_range(resources, candidate_address, size)
                   && !module_mappings.occupied(&resources, candidate_address, candidate_address + size)
                   && !occupied_range(resources, candidate_address, size);
        };
        if (address <= hw::user_end - new_size && free_range(address + old_size, added))
        {
            return address;
        }
        if (!may_move)
        {
            return Status::no_memory("mremap cannot grow in place");
        }
        if (const auto candidate = first_fit(resources, new_size); candidate && free_range(candidate, new_size))
        {
            return candidate;
        }
        return Status::no_memory("native virtual address window exhausted");
    };
    {
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        if (auto planned = plan(); !planned)
        {
            return planned.status();
        }
        if (added / hw::page_size > Pages::capacity - resources.native_pages.size())
        {
            return Status::no_memory("native process page capacity exceeded");
        }
        if (auto status = caller.limits.admit(virtual_pages(resources) + added / hw::page_size, hw::page_size); !status)
        {
            return status;
        }
    }
    auto retirement_result = PageRetirementReservation::reserve();
    if (!retirement_result)
    {
        return retirement_result.status();
    }
    auto retirement = std::move(retirement_result.value());
    StagedRange staged;
    // A shared file extends with its next pages. Anonymous tails start cold.
    if (auto status = kind.file     ? staged.stage(
                                          added,
                                          kind.flags,
                                          true,
                                          kind.file,
                                          kind.next_page * hw::page_size,
                                          nullptr,
                                          kind.file_size,
                                          false,
                                          kind.sealed_readonly
                                      )
                      : kind.locked ? staged.stage(added, kind.flags, kind.shared_anonymous, {}, 0, nullptr, 0)
                                    : staged.defer(added, kind.flags, kind.shared_anonymous);
        !status)
    {
        return status;
    }
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    auto planned = plan();
    if (!planned)
    {
        return planned.status();
    }
    const uptr target = planned.value();
    if (kind.locked)
    {
        staged.lock_pages();
    }
    if (auto status = caller.limits.admit(virtual_pages(resources) + added / hw::page_size, hw::page_size); !status)
    {
        return status;
    }
    if (target == address)
    {
        const auto end = record_at(resources.native_pages, address + old_size);
        if (end - record_at(resources.native_pages, address) != old_size / hw::page_size)
        {
            return Status::fault("mremap range changed while staged");
        }
        if (auto status = install_range(resources, staged, retirement, address + old_size, added, end, 0); !status)
        {
            return status;
        }
        return address;
    }
    Pages candidate;
    if (auto status = candidate.reserve(page_pool, resources.native_pages.size() + added / hw::page_size, true);
        !status)
    {
        return status;
    }
    const auto& pages = resources.native_pages;
    const usize old_pages = old_size / hw::page_size;
    const usize first = record_at(pages, address), last = record_at(pages, address + old_size);
    if (last - first != old_pages)
    {
        return Status::fault("mremap range changed while staged");
    }
    // In address order: what lies below the new place, the moved records, the
    // added pages, what lies above.
    const usize place = target == address ? first : record_at(pages, target);
    auto copy_others = [&](usize from, usize to)
    {
        auto status = candidate.append(pages, from, to < first ? to : first);
        return status ? candidate.append(pages, from > last ? from : last, to) : status;
    };
    if (auto status = copy_others(0, place); !status)
    {
        return status;
    }
    for (usize index = first; index < last; ++index)
    {
        smp::rcu_checkpoint();
        const auto* frame = pages[index].reservation() ? pages.frame(index) : owned_frame(pages, pages[index]);
        if (!frame)
        {
            return Status::fault("mremap copy lost exact frame authority");
        }
        auto record = pages[index];
        record.virtual_address = target + (record.virtual_address - address);
        if (auto status = candidate.push_back(record, *frame); !status)
        {
            return status;
        }
    }
    auto rollback = [&]
    {
        if (auto released = retirement.release_range(candidate, target + old_size, added); !released)
        {
            runtime_failure = released;
        }
    };
    auto status = staged.transfer(candidate, target + old_size);
    if (status)
    {
        status = copy_others(place, pages.size());
    }
    if (status)
    {
        // Rebuilding the gap from page records would lose unbacked arenas.
        sched::MemoryMap trimmed{&page_pool};
        status = updated_memory_map(resources.memory, {}, address, address + old_size, trimmed);
        if (status)
        {
            status = replace_native_pages(resources, candidate, target, target + new_size, false, &trimmed);
        }
    }
    if (!status)
    {
        rollback();
        return status;
    }
    if (auto status = candidate.clear(); !status)
    {
        runtime_failure = status;
    }
    return target;
}

// The whole call holds mm (the break and the records it checks); its mmap
// stages anonymous frames under it, which ranks allow.
Result<uptr> native_brk(sched::ProcessResources& caller, uptr address, bool privileged)
{
    auto& resources = caller.vm();
    const MappedRetirement retired_files{resources};
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    if (resources.mm.dead)
    {
        return Status::no_process("native address space was torn down");
    }
    if (!address)
    {
        return resources.program_break;
    }
    if (resources.program_break_base < hw::user_begin || resources.program_break_limit >= hw::user_end
        || address < resources.program_break_base || address > resources.program_break_limit)
    {
        return Status::no_memory("native program break outside heap window");
    }
    if (address - resources.program_break_base > caller.limits.data.current)
    {
        return Status::no_memory("process data quota exceeded");
    }
    const uptr old_end = (resources.program_break + hw::page_size - 1) & ~(hw::page_size - 1);
    const uptr new_end = (address + hw::page_size - 1) & ~(hw::page_size - 1);
    if (new_end > old_end)
    {
        // Unlike MAP_FIXED, brk must never replace an intervening mapping.
        if (occupied_range(resources, old_end, new_end - old_end))
        {
            return Status::no_memory("native heap growth overlaps an existing mapping");
        }
        if (module_mappings.occupied(&resources, old_end, new_end))
        {
            return Status::no_memory("native heap growth overlaps a module file mapping");
        }
        auto mapped = native_mmap(
            caller,
            old_end,
            new_end - old_end,
            posix::prot_READ | posix::prot_WRITE,
            posix::map_PRIVATE | posix::map_ANONYMOUS | posix::map_FIXED,
            ~uptr{0},
            0,
            nullptr,
            0,
            {},
            true,
            {},
            privileged
        );
        if (!mapped)
        {
            return mapped.status();
        }
    }
    else if (new_end < old_end)
    {
        if (auto status = native_munmap(resources, new_end, old_end - new_end); !status.ok())
        {
            return status;
        }
    }
    resources.program_break = address;
    return address;
}

Status store(Pages& pages, uptr address, const void* data, usize count)
{
    const auto* bytes = static_cast<const std::byte*>(data);
    while (count)
    {
        const uptr base = address & ~(hw::page_size - 1);
        const usize index = record_at(pages, base);
        auto* mapping = index < pages.size() && pages[index].virtual_address == base ? &pages[index] : nullptr;
        if (!mapping)
        {
            return Status::fault("image destination is unmapped");
        }
        usize offset = address & (hw::page_size - 1);
        usize chunk = hw::page_size - offset;
        if (chunk > count)
        {
            chunk = count;
        }
        copy_bytes(reinterpret_cast<void*>(mapping->physical_address + offset), bytes, chunk);
        address += chunk;
        bytes += chunk;
        count -= chunk;
    }
    return Status::success();
}

namespace
{
enum class ForkRetry
{
    none,
    shortage,
    shared
};

struct ForkRequest
{
    uptr stack;
    bool vfork;
    linux_bootstrap::ForkAttributes attributes;
    ForkRetry retry{};
};

bool fork_stopped(
    [[maybe_unused]] Kernel& kernel,
    sched::ProcessControlBlock& process,
    [[maybe_unused]] sched::ThreadId calling_tid,
    bool& complete
)
{
    if (jobctl_stop_decided(process))
    {
        complete = false;
        return true;
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (process.resources().personality == Personality::linux)
    {
        auto* caller = kernel.scheduler().find_thread(process.pid(), calling_tid);
        return caller && private_fork_stop(kernel, process, *caller, complete);
    }
#endif
    return false;
}

i64 fork_attempt(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessControlBlock* process,
    sched::ThreadId calling_tid,
    bool& complete,
    const sched::PinnedDescription* control,
    ForkRequest& spawn
)
{
    constexpr bool share = copy_on_write_fork;
    const auto vfork = spawn.vfork;
    const auto sequence = process->resources().vm().mm.translation_sequence.load(std::memory_order_acquire);
    auto result = vfork ? kernel.scheduler().stage_vfork(pid) : kernel.posix().fork(pid, false);
    if (!result)
    {
        return error(result.status());
    }
    const auto child_pid = result.value();
    auto* child = kernel.scheduler().staged_fork(pid, child_pid);
    if (!child)
    {
        return error(Status::fault("native fork lost its embryo"));
    }
    // An embryo has no waits, descendants or exit report.
    const auto rollback = [&]
    {
        const SignalHold signal_hold;
        if (child->leader().entry_stack.pool)
        {
            if (auto status = retire_native_thread(child->leader()); !status)
            {
                runtime_failure = status;
                started = false;
                return;
            }
        }
#ifdef OK_PRIVATE_POLL_MASK
        private_signal_retire(child_pid);
#endif
        release_process_memory(*child);
        if (auto status = kernel.scheduler().discard_fork(pid, child_pid); !status)
        {
            runtime_failure = status;
        }
        if (!runtime_failure)
        {
            started = false;
        }
    };
    if (auto status = prepare_native_thread(child->leader()); !status)
    {
        rollback();
        return error(status);
    }
#ifdef OK_PROCESS_COST_MODEL
    if (process_cost.after_snapshot)
    {
        process_cost.after_snapshot(process->resources());
    }
#endif
    if (vfork)
    {
        if (!runtime_kernel || !process->resources().native_space.root)
        {
            rollback();
            return error(Status::would_block("vfork parent is busy"));
        }
        using Outcome = sched::SchedulerState::ClaimOutcome;
        const bool wait = spawn.retry != ForkRetry::none;
        const auto outcome = freeze_vfork(kernel.scheduler(), pid, calling_tid, wait);
        // A group stop could win while the wait released the signal gate.
        if (wait && fork_stopped(kernel, *process, calling_tid, complete))
        {
            if (outcome == Outcome::claimed)
            {
                kernel.scheduler().unfreeze(pid, calling_tid);
            }
            rollback();
            complete = false;
            return 0;
        }
        if (outcome == Outcome::claimed)
        {
            auto& borrower = child->resources();
            borrower.vfork_memory = &process->resources().vm();
            borrower.native_space = borrower.vm().native_space;
        }
        else if (outcome != Outcome::busy || spawn.retry == ForkRetry::shortage)
        {
            rollback();
            return error(Status::would_block("vfork parent is in transition"));
        }
        child->resources().vfork_claimer = calling_tid;
    }
    // The copy runs under the parent's mm (its records and translations); a
    // failure leaves it before rollback takes the child's mm.
    bool fatal = false;
    const auto copied = [&]() -> Status
    {
        if (child->resources().vfork_memory)
        {
            return {};
        }
        const bool local = !vfork && kernel.scheduler().current_pid() == pid && !process->resources().vfork_memory
                           && kernel.scheduler().single_threaded(*process);
        const smp::ProcessWork work{smp::ProcessPhase::mappings, local};
        std::optional<ShmGate::Guard> mappings(std::in_place, shm_gate);
        if (!mappings->status())
        {
            return mappings->status();
        }
        auto& parent = process->resources().vm();
        // Only this thread can add a named mapping to an unlisted mm.
        if (local && !parent.shm_previous)
        {
            mappings.reset();
        }
        const sched::AddressSpaceGate::Hold hold(parent.mm);
        // stage_vfork skipped the map. Ordinary fork needs a refresh only after a change.
        if (vfork || sequence != parent.mm.translation_sequence.load(std::memory_order_relaxed))
        {
            if (auto status = child->resources().memory.clone_from(parent.memory); !status)
            {
                return status;
            }
        }
        child->resources().vectors = parent.vectors;
        child->resources().stack_begin = parent.stack_begin;
        child->resources().stack_end = parent.stack_end;
        auto& pages = child->resources().native_pages;
        if (auto status = pages.reserve(page_pool, parent.native_pages.size(), true); !status)
        {
            return status;
        }
        bool named = false;
        ForkWrites writes;
        auto& source = parent.native_pages;
        if (!source.exact_frames())
        {
            return Status::fault("fork lacks frame authority");
        }
        while (pages.size() < source.size())
        {
            smp::rcu_checkpoint();
            const usize first = pages.size();
            const auto& page = source[first];
            if (cold_segment(page))
            {
                if (auto status = pages.push_back(page, {}); !status)
                {
                    return status;
                }
                continue;
            }
            if (page.deferred & hw::PageMapping::demand_shared)
            {
                if (vfork && spawn.retry != ForkRetry::shared)
                {
                    // Prefer borrowing, but a slow sibling can force a final copy.
                    spawn.retry = ForkRetry::shared;
                    return Status::would_block("vfork requires a shared reservation");
                }
                // Establish the common backing before a second owner exists.
                if (auto populated = populate_batch(parent, first, source.size()); !populated)
                {
                    return populated.status();
                }
            }
#ifdef OK_MEMORY_PRESSURE
            if (page.packed())
            {
                if (auto status = packed_pages.retain(page_pool, page.block_id); !status)
                    return status;
                if (auto status = pages.push_back(page, {}); !status)
                {
                    if (auto released = packed_pages.drop(page_pool, page.block_id); !released)
                        runtime_failure = released;
                    return status;
                }
                continue;
            }
#endif
            if (page.reservation())
            {
                usize end = first + 1;
                while (end < source.size() && end - first < 64 && source[end].reservation() && !source[end].packed()
                       && !(source[end].deferred & hw::PageMapping::demand_shared))
                {
                    ++end;
                }
                if (auto status = page_pool.reserve_user(end - first); !status)
                {
                    return status;
                }
                if (auto status = pages.append(source, first, end); !status)
                {
                    static_cast<void>(page_pool.cancel_user(end - first));
                    return status;
                }
                continue;
            }
            if (page.deferred)
            {
                return Status::fault("invalid fork reservation");
            }
            if (share && !page.shm)
            {
                usize end = first;
                while (end < source.size() && end - first < 64 && !source[end].shm && !source[end].deferred)
                {
                    if (source[end].physical_address != source.frame(end)->address)
                    {
                        return Status::fault("fork lost its frame token");
                    }
                    ++end;
                }
                auto retained = page_pool.fork_private({source.frame(first), end - first});
                if (!retained)
                {
                    return retained.status();
                }
                if (const auto count = retained.value())
                {
#ifdef OK_PROCESS_COST_MODEL
                    ++process_cost.fork_batches;
#endif
                    if (auto status = pages.append(source, first, first + count); !status)
                    {
                        for (usize i = 0; i < count; ++i)
                            static_cast<void>(page_pool.release_reference(*source.frame(first + i)));
                        return status;
                    }
                    for (usize i = first; i < first + count; ++i)
                    {
                        // Read-only and already withheld mappings are identical.
                        if (pages[i].flags & hw::page_write)
                        {
                            writes.add(i);
                            settle_access(pages[i], pages[i].flags, false);
                        }
                    }
                    auto& counter = copy_on_write_stats.shared;
                    counter.store(counter.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
                    continue;
                }
            }
            const auto* source_frame = owned_frame(parent.native_pages, page);
            if (!source_frame)
            {
                return Status::fault("fork page lost exact frame authority");
            }
            std::span<std::byte> destination;
            if (ordinary(page))
            {
                if (auto status = disk::inherit(child->resources(), page, *source_frame); !status)
                {
                    return status;
                }
                if (share && (page.flags & hw::page_write) && pages[first].copy_on_write)
                {
                    writes.add(first);
                }
                continue;
            }
            if (page_pool.is_shared(source_frame->address))
            {
                const auto owner = *source_frame;
                if (auto status = retain_page_reference(owner); !status)
                {
                    return status;
                }
                if (auto status = pages.push_back(page, owner); !status)
                {
                    static_cast<void>(release_page_reference(owner));
                    return status;
                }
            }
            else if (
                auto status = share ? share_private_page(pages, page, *source_frame, page_pool)
                                    : allocate(pages, page.virtual_address, page.flags, false, &destination);
                !status.ok()
            )
            {
                return status;
            }
            else if (!share)
            {
                settle_access(pages[pages.size() - 1], intended_access(page), true);
                copy_bytes(destination.data(), reinterpret_cast<const void*>(source_frame->address), hw::page_size);
            }
            if (share && (page.flags & hw::page_write) && pages[first].copy_on_write)
            {
                writes.add(first);
            }
            pages[pages.size() - 1].private_anonymous = page.private_anonymous;
            pages[pages.size() - 1].sealed_readonly = page.sealed_readonly;
            if (page.shm)
            {
                auto& copy = pages[pages.size() - 1];
                copy.shm = 0;
                if (auto status = shared_files.retain_mapping(shared_files.mapped_file(page.shm_slot), 1); !status)
                {
                    return status;
                }
                copy.shm = page.shm;
                copy.shm_slot = page.shm_slot;
                copy.shm_page = page.shm_page;
                named = true;
            }
        }
        for (auto& page : pages)
        {
            page.locked = false;
        }
        if (named)
        {
            if (!mappings)
                return Status::fault("fork found an unlisted named mapping");
            if (auto status = remember_shm(child->resources()); !status)
            {
                return status;
            }
        }
        if (!child->resources().memory.area_count())
        {
            // A boot or model space may have records but no area directory yet.
            sched::MemoryMap initial{&page_pool};
            if (auto status = page_memory_map(pages, initial); !status)
            {
                return status;
            }
            child->resources().memory = std::move(initial);
        }
        // Copy the attachment masks under the same mm hold as their aliases.
        if (!sysv_fork(parent, child->resources(), child_pid))
            return Status::no_memory("System V attachment table is full");
        // Retain and allocation already validated every exact token.
        auto child_space = hw::create_space(pages.view());
        if (!child_space)
        {
            return child_space.status();
        }
        // The child is not runnable yet and no other CPU can name it: its
        // handle is stored without its own mm (one mm per CPU).
        child->resources().native_space = child_space.value();
        // The child flags record exactly which writes must be withheld.
        check_translation_writer(parent, "fork withholds the parent's writes");
        if (share)
        {
            if (auto status =
                    withhold_shared_writes(parent.native_pages, parent.native_space, page_pool, &pages, &writes);
                !status)
            {
                fatal = true;
                return status;
            }
        }
        return {};
    }();
    if (fatal)
    {
        rollback();
        runtime_failure = copied;
        started = false;
        return error(copied);
    }
    if (!copied)
    {
        if (vfork && copied.code() == StatusCode::no_memory)
        {
            spawn.retry = ForkRetry::shortage;
        }
        rollback();
        return error(copied);
    }
    // Module file mappings (module-files.md row 15): the child gets a copy of
    // each (map_open), under the parent's mm; its space has no translation
    // of them yet. A failure leaves the copies made to the child's teardown.
    const auto areas_copied = [&]() -> Status
    {
        if (child->resources().vfork_memory)
        {
            return {};
        }
        auto& parent = process->resources().vm();
        const sched::AddressSpaceGate::Hold hold(parent.mm);
        return module_mappings.drain(
            [&](ModuleMappings::Pending& pending, usize& cursor)
            { return module_mappings.copy(&parent, &child->resources(), pending, cursor, child->credentials().euid); }
        );
    }();
    if (!areas_copied)
    {
        if (vfork && areas_copied.code() == StatusCode::no_memory)
        {
            spawn.retry = ForkRetry::shortage;
        }
        rollback();
        return error(areas_copied);
    }
    // Reserve after copying the file table so the child cannot inherit its pidfd.
    std::optional<sched::DescriptorReservation> pidfd;
    if (spawn.attributes.pidfd)
    {
        auto reserved = kernel.scheduler().prepare_descriptor(pid);
        if (!reserved)
        {
            rollback();
            return error(reserved.status());
        }
        pidfd.emplace(std::move(reserved.value()));
        const i32 fd = pidfd->descriptor();
        if (!uaccess::copy_to_user(
                process->resources().vm().native_space,
                spawn.attributes.pidfd_address,
                &fd,
                sizeof(fd)
            ))
        {
            rollback();
            return -14;
        }
    }
    child->leader().tls.set_tid_address = spawn.attributes.set_tid ? spawn.attributes.child_tid : 0;
    child->leader().tls.clear_tid_address = spawn.attributes.clear_tid ? spawn.attributes.child_tid : 0;
    if (spawn.stack)
    {
        lu::NativeBridge<lu::configured_native_profile()>::set_stack_pointer(child->leader().native_frame, spawn.stack);
    }
    if (auto status = encode_result(*child, child->leader().native_frame, 0); !status.ok())
    {
        rollback();
        return error(status);
    }
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
    // Keep the hidden signal owner reserved through publication or rollback.
    const SignalHold signal_hold;
    if (auto status = private_signal_fork(kernel, pid, calling_tid, child_pid, spawn.attributes.clear_handlers);
        !status)
    {
        rollback();
        return error(status);
    }
#endif
    // Only a private address space inherits the calling thread's registration.
    auto& registration = rseq::registrations[child->leader().entry_stack.slot];
    registration = {};
    if (!vfork && process->resources().personality == Personality::linux)
    {
        if (const auto* caller = kernel.scheduler().find_thread(pid, calling_tid))
        {
            registration = rseq::registrations[caller->entry_stack.slot];
        }
    }
    child->leader().native_active = true;
    child->leader().syscall_pending = false;
    // Publication (spec 4.12): under the task table and the parent's task
    // lock. A parent with a pending exit (a kill of its group meanwhile, a
    // fatal decision) undoes the child; the call stays pending and the
    // parent exits at its next pick, so no child escapes a group kill.
#ifdef OK_PRIVATE_POLL_MASK
    if (auto* parent = kernel.scheduler().find(pid))
    {
        if (const auto* caller = kernel.scheduler().find_thread(pid, calling_tid))
        {
            private_condemn_pending(kernel, *parent, *caller);
        }
    }
    const bool cpu_limited = child->resources().limits.other[0].current != ~u64{0};
#endif
    if (auto status = kernel.scheduler().publish_fork(pid, child_pid, control); !status)
    {
        rollback();
        if (status.code() != StatusCode::interrupted)
        {
            return error(status);
        }
        complete = false;
        return 0;
    }
#ifdef OK_PRIVATE_POLL_MASK
    // The child now has a visible timer slot. Signal admission still excludes entry.
    if (cpu_limited)
    {
        cpu_limit_changed(kernel, *child);
    }
#endif
    if (pidfd)
    {
        pidfd->publish_pidfd(static_cast<u32>(child_pid));
    }
    return static_cast<i64>(child_pid);
}
} // namespace

i64 fork_process(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessControlBlock* process,
    sched::ThreadId calling_tid,
    bool& complete,
    const sched::PinnedDescription* control
)
{
    // A vfork-style clone's child stack (linux_vfork), taken before any
    // failure path so that it never outlives this call.
    ForkRequest spawn{
        linux_bootstrap::take_vfork_stack(),
        linux_bootstrap::take_vfork_request(),
        linux_bootstrap::take_fork_attributes()
    };
    // A stop won the signal gate before dispatch. SIGCONT requeues the caller.
    if (fork_stopped(kernel, *process, calling_tid, complete))
    {
        return complete ? -4 : 0; // EINTR without a qualified restart site.
    }
    const auto result = fork_attempt(kernel, pid, process, calling_tid, complete, control, spawn);
    if (spawn.retry != ForkRetry::none && runtime_failure)
    {
        // Rollback has retired the first embryo, including all partial charges.
        return fork_attempt(kernel, pid, process, calling_tid, complete, control, spawn);
    }
    return result;
}
} // namespace runtime_detail

Status prepare_memory()
{
#ifdef OK_KERNEL_FREESTANDING
    if (memory_preparation_attempted)
    {
        return memory_preparation;
    }
    memory_preparation_attempted = true;
    // Discovery belongs to kernel boot; the runtime only requires its result.
    memory_preparation = boot::discover_kernel_memory(emit).status;
    return memory_preparation;
#else
    return Status::unsupported("hosted tests do not discover firmware");
#endif
}
} // namespace ok::user::native

// Backend translation tables are kernel objects of the native page pool.
ok::Result<ok::uptr> ok::arch::execution::allocate_table_pages(usize pages, usize alignment)
{
    return user::native::page_pool.allocate_object_run(pages, alignment);
}

ok::Status ok::arch::execution::release_table_pages(uptr address, usize pages)
{
    return user::native::page_pool.release_object_run(address, pages);
}

// The definition of uaccess's weak hook (ok/user/uaccess.hpp). Qualified, so
// it can only be the function the header declares (a definition inside the
// inline runtime_detail namespace would be another one and leave the hook
// null).
ok::Status ok::user::native::resolve_user_access(
    const arch::execution::AddressSpace& space,
    uptr address,
    usize size,
    bool write,
    const uaccess::Attempt* attempt
)
{
    if (!smp::check_class_wait(__func__))
    {
        return Status::denied("cannot resolve user access in this context");
    }
    auto* owner = space_owner(space);
    if (!owner)
    {
        return attempt ? (*attempt)() : Status::no_process("user space has no live owner");
    }
    auto& resources = owner->resources().vm();
    // Pages of module file mappings the access reaches are asked of their
    // module with no lock held (module-files.md row 15).
    const usize populated = populate_module_pages(resources, address, size);
    std::optional<sched::AddressSpaceGate::Hold> hold;
    const usize restored = hold_restored(hold, resources, {{address, size}});
    if ((populated || restored) && !attempt)
    {
        return Status{};
    }
    if (!same_space(resources.native_space, space))
    {
        return attempt ? (*attempt)() : Status::not_found("user space was replaced");
    }
    usize resolved{populated + restored};
    if (auto grown = grow_stack(resources, address); grown)
    {
        resolved += grown.value();
    }
    else if (grown.status().code() != StatusCode::no_memory)
    {
        runtime_failure = grown.status();
    }
    auto supplied = populate_access(resources, address, size, write);
    if (!supplied)
    {
        return attempt ? Status::fault("user page allocation failed") : supplied.status();
    }
    resolved += supplied.value();
    if (write)
    {
        auto changed = resolve_withheld(resources, space, address, size);
        if (!changed)
        {
            if (changed.status().code() != StatusCode::no_memory)
            {
                runtime_failure = changed.status();
            }
            return attempt ? Status::fault("copy-on-write resolution failed") : changed.status();
        }
        resolved += changed.value();
    }
    // Under mm no translation is mid-replacement, so a range that is still
    // inaccessible with nothing resolved is a genuine fault: fail without
    // repeating the copy.
    if (attempt && !resolved && !arch::execution::user_range(space, address, size, write))
    {
        return Status::fault("user range is not accessible");
    }
    if (attempt)
    {
        return (*attempt)();
    }
    return resolved ? Status{} : Status::not_found("no withheld page in the user range");
}

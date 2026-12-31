// A pinned slot protects ownership. The image gate precedes the task table
// and individual task lock. Descriptor observations never take position locks.
#include "../fs/inotify.hpp"
#include "../ipc/mqueue.hpp"
#include "../smp/cpu_time.hpp"
#include "network_accounting.hpp"
#include "ok/abi/linux_auxv.hpp"
#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_open.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/core/kernel.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/smp/hotplug.hpp"
#include "ok/user/linux_route_dump.hpp"
#include "ok/user/native_shared_files.hpp"
#include "storage_accounting.hpp"

#include <algorithm>

namespace ok
{
namespace
{
[[nodiscard]] Kernel& kernel_of(void* context)
{
    return *static_cast<Kernel*>(context);
}

class TaskTableHold final
{
public:
    explicit TaskTableHold(sched::SchedulerState& scheduler)
        : lock_(scheduler.task_table_lock())
        , taken_(!lock_.owned_by_current_cpu())
    {
        if (taken_)
        {
            lock_.lock();
        }
    }

    ~TaskTableHold()
    {
        if (taken_)
        {
            lock_.unlock();
        }
    }

    TaskTableHold(const TaskTableHold&) = delete;
    TaskTableHold& operator=(const TaskTableHold&) = delete;

private:
    sched::TaskTableLock& lock_;
    bool taken_;
};

usize list_pids(void* context, u64 after, std::span<u64> out)
{
    usize count = 0;
    const TaskTableHold table{kernel_of(context).scheduler()};
    // An insertion into the ascending result, dropping what does not fit.
    for (const auto& process : kernel_of(context).scheduler().processes())
    {
        const u64 pid = process.pid();
        if (pid <= after || (count == out.size() && pid > out[count - 1]))
        {
            continue;
        }
        usize at = count < out.size() ? count++ : count - 1;
        for (; at && out[at - 1] > pid; --at)
        {
            out[at] = out[at - 1];
        }
        out[at] = pid;
    }
    return count;
}

[[nodiscard]] char state_of(const sched::ProcessControlBlock& process)
{
    if (process.departed())
    {
        return 'Z';
    }
    if (process.job_control().stopped)
    {
        return 'T';
    }
    const auto state = process.state();
    if (state != sched::ProcessState::running && state != sched::ProcessState::runnable)
    {
        return 'S';
    }
    // The kernel's own records (idle, drivers, modules) stay runnable without
    // work: Linux's idle kernel threads.
    return process.execution() == sched::ProcessExecution::kernel_thread ? 'I' : 'R';
}

void count_pages(const sched::ProcessResources& resources, fs::ProcProcess& out)
{
    // A shared frame counts once per mapping, a reservation only in VSZ.
    out.virtual_pages = resources.native_pages.size() + resources.memory.unbacked_bytes() / arch::execution::page_size;
    for (const auto& page : resources.native_pages)
    {
        // Truncate leaves an address reservation with its intended access.
        const bool revoked = page.shm & arch::execution::PageMapping::shm_revoked;
        const auto flags = page.deferred         ? page.deferred
                           : revoked             ? page.shm
                           : page.sampled_access ? page.sampled_access
                                                 : page.flags;
        const bool resident = !page.deferred && !revoked;
        out.resident_pages += resident;
        out.shared_pages += resident && page.shm && !page.private_anonymous;
        out.text_pages += bool(flags & arch::execution::page_execute);
        out.data_pages += bool((flags & arch::execution::page_write) || page.copy_on_write);
        if (page.virtual_address >= arch::execution::user_begin && page.virtual_address < arch::execution::user_end)
        {
            if (!out.first || page.virtual_address < out.first)
            {
                out.first = page.virtual_address;
            }
            if (page.virtual_address >= out.last)
            {
                out.last = page.virtual_address + arch::execution::page_size;
            }
        }
    }
}

user::Credentials reader_ids(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    if (auto reader = scheduler.pin(scheduler.current_pid()))
    {
        bool dumpable;
        return reader->proc_credentials(dumpable);
    }
    return kernel.posix().user_credentials();
}

bool private_links(
    bool self,
    user::Credentials reader,
    const sched::ProcessControlBlock& process,
    user::Credentials& ids
)
{
    bool dumpable;
    ids = process.proc_credentials(dumpable);
    return self || !reader.euid
           || (dumpable && reader.euid == ids.uid && ids.euid == ids.uid && ids.suid == ids.uid
               && reader.egid == ids.gid && ids.egid == ids.gid && ids.sgid == ids.gid);
}

bool private_links(bool self, user::Credentials reader, const sched::ProcessControlBlock& process)
{
    user::Credentials ids;
    return private_links(self, reader, process, ids);
}

bool describe(
    void* context,
    u64 pid,
    fs::ProcProcess& out,
    std::optional<u64> after = {},
    fs::ProcSample sample = fs::ProcSample::memory
)
{
    auto& scheduler = kernel_of(context).scheduler();
    const auto reader = reader_ids(kernel_of(context));
    const bool self = scheduler.current_pid() == pid;
    // mm precedes the table. A pin keeps the record, but reap may hide it.
    const auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return false;
    }
    u64 lender{};
    arch::execution::AddressSpace borrowed{};
    {
        const sched::AddressSpaceGate::Hold mm{pin->resources().mm};
        {
            const TaskTableHold table{scheduler};
            if (!pin.slot()->names(pid) || pin->resources().replacing_image)
            {
                return false;
            }
            const sched::TaskGuard task{*pin.slot()};
            const auto* process = pin.get();
            // The frozen image remains readable until teardown under mm.
            if (pin.slot()->transition == sched::GroupTransition::exit && pin->resources().mm.dead
                && !process->departed())
            {
                return false;
            }
            out = {
                .pid = process->pid(),
                .parent = process->parent_pid(),
                .group = process->process_group_id(),
                .session = process->session_id(),
                .state = state_of(*process),
                .kernel = process->execution() == sched::ProcessExecution::kernel_thread
            };
            out.image = process->address_space_id();
            out.inspect = private_links(self, reader, *process, out.credentials);
            if (sample == fs::ProcSample::identity)
            {
                return true;
            }
            if (sample == fs::ProcSample::io)
            {
                if (out.inspect)
                {
                    out.io = process->io_totals();
                }
                return true;
            }
            static_cast<void>(out.name.assign(process->shown_name()));
            out.oom = pin->resources().oom;
            out.threads = static_cast<u32>(process->live_count());
            out.nice = process->leader().nice;
            out.processor = static_cast<u32>(process->last_cpu());
            if (sample == fs::ProcSample::memory && !after)
            {
                const auto usage = scheduler.cpu_usage(*process, 0);
                const auto children = scheduler.cpu_usage(*process, -1);
                out.cpu_ns = usage.user;
                out.system_ns = usage.system;
                out.child_user_ns = children.user;
                out.child_system_ns = children.system;
            }
            out.start_ns = process->start_ns();
            if (after)
            {
                const sched::ThreadControlBlock* next = nullptr;
                for (const auto& thread : process->thread_records())
                {
                    if (thread.slot_state == sched::ThreadSlotState::live && thread.tid > *after
                        && (!next || thread.tid < next->tid))
                    {
                        next = &thread;
                    }
                }
                if (!next)
                {
                    return false;
                }
                out.tid = next->tid;
                const auto usage = scheduler.thread_usage(*process, *next);
                out.cpu_ns = usage.user;
                out.system_ns = usage.system;
                if (next->start_ns)
                {
                    out.start_ns = next->start_ns;
                }
                out.nice = next->nice;
                out.processor = next->last_cpu;
                static_cast<void>(out.name.assign(process->thread_name(*next)));
                if (!out.kernel && out.state != 'T')
                {
                    out.state =
                        next->state == sched::ProcessState::running || next->state == sched::ProcessState::runnable
                            ? 'R'
                            : 'S';
                }
            }
            if (out.state == 'Z')
            {
                return true;
            }
            const auto line = process->command_line();
            static_assert(sched::max_command_line <= std::tuple_size_v<decltype(out.command_line)>);
            for (const char value : line)
            {
                out.command_line[out.command_line_size++] = value;
            }
            if (sample != fs::ProcSample::memory)
            {
                return true;
            }
            if (const auto* owner = process->resources().vfork_memory)
            {
                borrowed = process->resources().native_space;
                for (const auto& candidate : scheduler.processes())
                {
                    if (&candidate.resources() == owner)
                    {
                        lender = candidate.pid();
                        break;
                    }
                }
                if (!lender)
                {
                    return true;
                }
            }
        }
        if (!lender)
        {
            count_pages(pin->resources(), out);
            return true;
        }
    }
    // Never nest mm gates. Keep the child snapshot without counts if the loan ended.
    const auto owner = scheduler.pin(lender);
    if (!owner)
    {
        return true;
    }
    const sched::AddressSpaceGate::Hold mm{owner->resources().mm};
    const auto& live = owner->resources().native_space;
    if (live.root != borrowed.root || live.slot != borrowed.slot || live.generation != borrowed.generation)
    {
        return true;
    }
    count_pages(owner->resources(), out);
    return true;
}

fs::ProcSystem describe_system(void* context)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    const auto& frames = kernel.memory().frames();
    fs::ProcSystem out{};
    out.clock_known = false;
    if (const auto sample = arch::realtime_sample(); sample)
    {
        out.uptime_ns = sample.value().monotonic.nanoseconds;
        const auto wall = sample.value().value;
        // The two clocks need not cross a second together.
        const auto seconds = static_cast<i64>(out.uptime_ns / time::nanoseconds_per_second);
        const bool borrow = wall.nanoseconds < out.uptime_ns % time::nanoseconds_per_second;
        if (wall.seconds > seconds || (wall.seconds == seconds && !borrow))
        {
            out.clock_known = true;
            out.boot_epoch_seconds = static_cast<u64>(wall.seconds - seconds - borrow);
        }
    }
    else if (const auto now = arch::monotonic_nanoseconds(); now)
    {
        out.uptime_ns = now.value();
    }
    out.page_size = arch::execution::page_size;
    out.total_memory = static_cast<u64>(frames.total_frames()) * out.page_size;
    out.free_memory = static_cast<u64>(frames.free_frames()) * out.page_size;
    out.available = frames.available() * out.page_size;
    const auto& stats = frames.counters;
    out.stolen = stats.stolen.load();
    out.packed = stats.packed.load();
    out.zero = stats.zero.load();
    out.bins = stats.bins.load();
    out.restored = stats.restored.load();
    out.kills = stats.kills.load();
    out.scanned = stats.scanned.load();
    out.stalls = memory::memory_stalls.sample(out.uptime_ns);
    {
        const TaskTableHold table{scheduler};
        out.created_processes = scheduler.created_processes();
        out.last_pid = scheduler.last_task_id();
    }
    const auto counts = scheduler.task_counts();
    out.running = counts.runnable;
    out.processes = counts.live;
    scheduler.sample_load(out.uptime_ns, counts.runnable);
    out.load = scheduler.load_average();
    uptr cached = 0, dirty = 0;
    for (const auto& cpu : fs::cache_delta)
    {
        cached += cpu.pages.load(std::memory_order_relaxed);
        dirty += cpu.dirty.load(std::memory_order_relaxed);
    }
    if (cached <= frames.total_frames())
    {
        out.cached_pages = cached;
        out.dirty_pages = dirty <= cached ? dirty : 0;
    }
    out.switches = scheduler.total_dispatches();
    out.online_cpus = smp::cpu_view().online;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (out.online_cpus & (u32{1} << cpu))
        {
            const auto time = smp::cpu_time[cpu].sample();
            out.times[cpu] = {time.user, time.system, time.idle};
        }
    }
    return out;
}

Status mount_information(Kernel& kernel, fs::ProcText& text)
{
    for (u32 slot = 0; slot < fs::mount_snapshot_capacity; ++slot)
    {
        fs::MountSnapshot mount;
        if (auto status = kernel.vfs().mount_snapshot(slot, mount); !status)
        {
            return status;
        }
        if (mount.state == fs::MountSnapshotState::unused || mount.state == fs::MountSnapshotState::detached)
        {
            continue;
        }
        const std::string_view path{mount.path.data(), mount.path_length};
        const auto type = path == "/proc"                                             ? "proc"
                          : path == "/sys"                                            ? "sysfs"
                          : path == "/dev"                                            ? "devfs"
                          : !slot || mount.state == fs::MountSnapshotState::owned_ram ? "ramfs"
                                                                                      : "none";
        text.number(slot).put(' ').number(mount.parent_id).put(" 0:").number(slot).put(" / ");
        for (char c : path)
        {
            if (c == ' ' || c == '\n' || c == '\t' || c == '\\')
            {
                text.put('\\').put('0' + ((c >> 6) & 7)).put('0' + ((c >> 3) & 7)).put('0' + (c & 7));
            }
            else
            {
                text.put(c);
            }
        }
        text.put(" rw - ").put(type).put(" none rw\n");
    }
    return {};
}

void show_limits(fs::ProcText& text, sched::ResourceLimits& limits)
{
    constexpr std::array<std::string_view, 16> names{
        "CPU time",
        "file size",
        "data size",
        "stack size",
        "core file size",
        "resident set",
        "processes",
        "open files",
        "locked memory",
        "address space",
        "file locks",
        "pending signals",
        "msgqueue size",
        "nice priority",
        "realtime priority",
        "realtime timeout"
    };
    constexpr std::array<std::string_view, 16> units{
        "seconds",
        "bytes",
        "bytes",
        "bytes",
        "bytes",
        "bytes",
        "processes",
        "files",
        "bytes",
        "bytes",
        "locks",
        "signals",
        "bytes",
        "",
        "",
        "us"
    };
    auto field = [&](u64 n)
    {
        if (n == ~u64{0})
        {
            text.put("unlimited");
        }
        else
        {
            text.number(n);
        }
        text.put(' ');
    };
    text.put("Limit                     Soft Limit           Hard Limit           Units\n");
    for (usize i = 0; i < names.size(); ++i)
    {
        const auto limit = limits.linux_limit(i);
        text.put("Max ").put(names[i]);
        for (usize j = names[i].size() + 4; j < 26; ++j)
        {
            text.put(' ');
        }
        field(limit.current);
        field(limit.maximum);
        text.put(units[i]).put('\n');
    }
}

// The pages of one area: what is resident, and with whom it is shared. Pss
// divides a page by the number of its users.
void area_pages(fs::ProcText& text, const sched::ProcessResources& resources, uptr first, uptr last)
{
    using arch::execution::PageMapping;
    u64 resident = 0, anonymous = 0, proportional = 0, locked = 0, packed = 0;
    std::array<u64, 4> kinds{};
    const auto& pages = resources.native_pages;
    const auto* page = std::lower_bound(
        pages.begin(),
        pages.end(),
        first,
        [](const PageMapping& record, uptr address) { return record.virtual_address < address; }
    );
    for (; page != pages.end() && page->virtual_address < last; ++page)
    {
        packed += page->packed();
        if (page->deferred || (page->shm & PageMapping::shm_revoked))
        {
            continue;
        }
        const bool file = (page->shm && !page->private_anonymous) || page->image;
        // The file holds its pages, too.
        const auto owners = pages.users(*page), users = file && owners > 1 ? owners - 1 : owners;
        const bool dirty = !file || (page->flags & arch::execution::page_write);
        ++resident;
        anonymous += !file;
        locked += page->locked;
        ++kinds[(users > 1 ? 0 : 2) + dirty];
        proportional += arch::execution::page_size / users;
    }
    constexpr u64 page_kib = arch::execution::page_size / 1024;
    const auto line = [&](std::string_view name, u64 kib)
    {
        text.put(name);
        for (usize i = name.size(); i < 16; ++i)
        {
            text.put(' ');
        }
        text.number(kib, 8).put(" kB\n");
    };
    line("Size:", (last - first) / 1024);
    line("KernelPageSize:", page_kib);
    line("MMUPageSize:", page_kib);
    line("Rss:", resident * page_kib);
    line("Pss:", proportional / 1024);
    line("Shared_Clean:", kinds[0] * page_kib);
    line("Shared_Dirty:", kinds[1] * page_kib);
    line("Private_Clean:", kinds[2] * page_kib);
    line("Private_Dirty:", kinds[3] * page_kib);
    line("Anonymous:", anonymous * page_kib);
    line("Swap:", packed * page_kib);
    line("Locked:", locked * page_kib);
}

Status process_detail(void* context, u64 pid, fs::ProcDetail what, fs::ProcText& text)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    auto pin = scheduler.pin(pid);
    if (!pin || pin->departed())
    {
        return Status::no_process("process ended");
    }
    if (what == fs::ProcDetail::mountinfo)
    {
        return mount_information(kernel, text);
    }
    const auto reader = reader_ids(kernel);
    const bool self = scheduler.current_pid() == pid;
    auto& resources = pin->resources();
    const sched::AddressSpaceGate::Hold mm{resources.mm};
    {
        const sched::TaskGuard task{*pin.slot()};
        if (what != fs::ProcDetail::limits && !private_links(self, reader, *pin.get()))
        {
            return Status::denied("private process detail");
        }
    }
    if (what == fs::ProcDetail::limits)
    {
        show_limits(text, resources.limits);
        return {};
    }
    const auto& vectors = resources.vectors;
    if (what == fs::ProcDetail::auxv)
    {
        for (usize i = 0; i < vectors.auxiliary_bytes; ++i)
        {
            text.put(static_cast<char>(vectors.auxiliary[i]));
        }
        if (resources.personality == sched::UserPersonality::linux && vectors.auxiliary_bytes)
        {
            using Aux = abi::linux_user::AuxvProfile<abi::linux_user::configured_native_profile()>;
            for (const uptr word : Aux::suffix)
            {
                for (usize i = 0; i < sizeof(word); ++i)
                {
                    text.put(reinterpret_cast<const char*>(&word)[i]);
                }
            }
        }
        return {};
    }
    if (what == fs::ProcDetail::environ)
    {
        if (text.offset() >= vectors.environment_bytes)
        {
            return {};
        }
        const auto left = vectors.environment_bytes - text.offset();
        const auto bytes = left < text.capacity() ? left : text.capacity();
        if (auto status = arch::execution::copy_from_user(
                resources.native_space,
                text.buffer().data(),
                vectors.environment + text.offset(),
                bytes
            );
            !status)
        {
            return status;
        }
        text.size(bytes);
        return {};
    }
    for (usize i = 0; i < resources.memory.area_count(); ++i)
    {
        const auto& area = *resources.memory.area(i);
        const auto permissions = area.permissions;
        if (!(permissions & memory::page_user))
        {
            continue;
        }
        text.hex(area.base, 2 * sizeof(uptr)).put('-').hex(area.base + area.length, 2 * sizeof(uptr)).put(' ');
        text.put(permissions & memory::page_read ? 'r' : '-')
            .put(permissions & memory::page_write ? 'w' : '-')
            .put(permissions & memory::page_execute ? 'x' : '-')
            .put(permissions & memory::page_shared ? 's' : 'p')
            .put(" 00000000 00:00 0 "); // Programs count on the last space.
        if (area.base < resources.stack_end && area.base + area.length > resources.stack_begin)
        {
            text.put("[stack]");
        }
        else if (area.base < resources.program_break && area.base + area.length > resources.program_break_base)
        {
            text.put("[heap]");
        }
        text.put('\n');
        if (what == fs::ProcDetail::smaps)
        {
            area_pages(text, resources, area.base, area.base + area.length);
        }
    }
    return {};
}

Result<PathString> executable_path(void* context, u64 pid)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    const auto reader = reader_ids(kernel);
    const bool self = scheduler.current_pid() == pid;
    auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return Status::not_found("process ended");
    }
    const sched::AddressSpaceGate::Hold mm{pin->resources().mm};
    const sched::TaskGuard task{*pin.slot()};
    if (!private_links(self, reader, *pin.get()))
    {
        return Status::denied("private executable path");
    }
    if (pin->departed() || pin->executable().empty())
    {
        return Status::not_found("no executable path");
    }
    PathString path;
    if (auto status = path.assign(pin->executable()); !status)
    {
        return status;
    }
    return path;
}

Result<PathString> working_path(void* context, u64 pid)
{
    auto& kernel = kernel_of(context);
    const auto reader = reader_ids(kernel);
    auto& scheduler = kernel.scheduler();
    const bool self = scheduler.current_pid() == pid;
    auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return Status::no_process("process ended");
    }
    auto& resources = pin->resources();
    const sched::FilesLock::Lock::Guard files(resources.files_lock.lock());
    const sched::TaskGuard task{*pin.slot()};
    if (!private_links(self, reader, *pin.get()))
    {
        return Status::denied("private directory");
    }
    if (pin->departed() || (resources.cwd_node && resources.cwd_path.empty()))
    {
        return Status::not_found("directory unreachable");
    }
    PathString path;
    if (auto status = path.assign(resources.cwd_node ? resources.cwd_path.view() : "/"); !status)
    {
        return status;
    }
    return path;
}

void append_number(PathString& text, u64 value)
{
    if (value >= 10)
    {
        append_number(text, value / 10);
    }
    static_cast<void>(text.append('0' + value % 10));
}

void address(std::array<u32, 4>& words, const net::IpAddress& ip)
{
    auto* bytes = reinterpret_cast<u8*>(words.data());
    for (usize i = 0; i < (ip.v4() ? 4u : 16u); ++i)
    {
        bytes[i] = ip[i];
    }
}

fs::ProcInterface interface(void* context)
{
    const net::ServiceScope service;
    auto& kernel = kernel_of(context);
    fs::ProcInterface out{};
    out.present = kernel.network_interface().configured();
    out.dropped = kernel.native_ethernet_executor().state().dropped;
    out.tx_dropped = kernel.transmit_backlog().dropped;
    for (auto& cpu : link_traffic)
    {
        out.rx_bytes += cpu.rx_bytes.load(std::memory_order_relaxed);
        out.received += cpu.rx.load(std::memory_order_relaxed);
        out.tx_bytes += cpu.tx_bytes.load(std::memory_order_relaxed);
        out.sent += cpu.tx.load(std::memory_order_relaxed);
        out.multicast += cpu.multicast.load(std::memory_order_relaxed);
        out.tx_errors += cpu.tx_errors.load(std::memory_order_relaxed);
    }
    return out;
}

std::optional<u64> temporary_iid(void* context)
{
    u64 iid{};
    auto bytes = std::as_writable_bytes(std::span{&iid, 1});
    const auto got = kernel_of(context).posix().getrandom(bytes, 1);
    return got && got.value() == bytes.size() ? std::optional<u64>{iid} : std::nullopt;
}

Result<i32> ipv6_conf(void* context, std::string_view key, std::optional<i32> value)
{
    auto& kernel = kernel_of(context);
    const bool admin = value && kernel.posix().user_credentials().euid == 0;
    using Access = net::ServiceScope::Access;
    const net::ServiceScope service{value ? Access::update : Access::inspect};
    auto result =
        kernel.network_interface()
            .ipv6_setting(key, value, admin, kernel.posix().entropy_source() ? temporary_iid : nullptr, context);
    if (result && value)
    {
        user::linux_bootstrap::RouteNotifications<abi::linux_user::configured_native_profile()>::publish(kernel);
    }
    return result;
}

Status adjust_oom(void* context, u64 pid, u64 image, i32 adjustment)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return Status::no_process("process ended");
    }
    const auto uid = kernel.posix().user_credentials().euid;
    const sched::AddressSpaceGate::Hold hold(pin->resources().mm);
    const sched::TaskGuard task{*pin.slot()};
    if (!pin.slot()->names(pid) || pin->departed() || pin->resources().replacing_image
        || pin->address_space_id() != image)
    {
        return Status::no_process("process image changed");
    }
    if (uid && uid != pin->credentials().euid)
    {
        return Status::denied("foreign memory adjustment");
    }
    return pin->resources().oom.adjust(adjustment, !uid);
}

u64 current(void* context)
{
    return kernel_of(context).scheduler().current_pid();
}
} // namespace

// No pointer or provider handle leaves these locked observations.
class sched::ProcObserver final
{
    static bool unix_socket(const OpenFileDescription& file)
    {
        return file.unix_endpoint || file.unix_write_pipe != invalid_description || file.unix_datagram;
    }

    static void desktop(SchedulerState& scheduler, DesktopHandle handle, fs::ProcDescriptor& out)
    {
        auto& objects = scheduler.desktop_objects_;
        out.inode = fs::anonymous_module_file_inode;
        if (handle.kind == DesktopKind::mqueue)
        {
            const mqueue::Lock::Guard hold(mqueue::lock);
            if (auto* q = mqueue::find(handle))
            {
                out.inode = handle.generation;
                static_cast<void>(out.target.assign("/"));
                static_cast<void>(out.target.append(q->name.size() ? q->name.view() : " (deleted)"));
            }
            return;
        }
        if (const auto* event = objects.eventfd(handle))
        {
            out.event_id = handle.generation;
            out.event_count = event->counter;
            out.semaphore = event->semaphore;
            static_cast<void>(out.target.assign("anon_inode:[eventfd]"));
        }
        else if (const auto* timer = objects.timerfd(handle))
        {
            out.clock = timer->clock;
            out.timer_ticks = timer->expirations;
            out.interval = timer->interval;
            out.remaining = timer->next;
            out.wall = timer->realtime;
            static_cast<void>(out.target.assign("anon_inode:[timerfd]"));
        }
        else if (const auto* signal = objects.signalfd(handle))
        {
            out.signal = true;
            out.mask = signal->mask.words;
            static_cast<void>(out.target.assign("anon_inode:[signalfd]"));
        }
        else
        {
            static_cast<void>(
                out.target.assign(handle.kind == DesktopKind::epoll ? "anon_inode:[eventpoll]" : "anon_inode:inotify")
            );
        }
    }

    static Status describe_file(SchedulerState& scheduler, const FileDescriptor& slot, fs::ProcDescriptor& out)
    {
        const OfdTableLock::Guard table(scheduler.ofd_table_);
        const auto* open = scheduler.open_description(slot.description);
        if (!open || !open->references)
        {
            return Status::not_found("description retired");
        }
        const auto& file = *open;
        using Codec = abi::linux_user::OpenCodec<abi::linux_user::configured_native_profile()>;
        out.flags = Codec::status_flags(file) | (slot.close_on_exec ? Codec::cloexec : 0);
        out.position = __atomic_load_n(&file.offset, __ATOMIC_RELAXED);
        out.installation = slot.installation;
        out.inode = file.proc_inode;
        out.mount = file.node ? file.mount_id + 1 : 0;
        auto& target = out.target;
        if (!file.open_path().empty())
        {
            return target.assign(file.open_path());
        }
        if (file.node)
        {
            return target.assign("(path too long)");
        }
        if (file.desktop)
        {
            desktop(scheduler, file.desktop, out);
            return {};
        }
        if (file.native_shared_file)
        {
            auto* service = scheduler.shared_memory_files();
            FixedString<256> name;
            if (!service || !service->describe(file.native_shared_file, name, out.inode))
            {
                return Status::not_found("shared file retired");
            }
            static_cast<void>(target.assign("/memfd:"));
            static_cast<void>(target.append(name.view()));
            return target.append(" (deleted)");
        }
        if (file.pid_target)
        {
            out.pid = file.pid_target;
            return target.assign("anon_inode:[pidfd]");
        }
        if (file.module_file)
        {
            out.inode = fs::anonymous_module_file_inode;
            return target.assign("anon_inode:[module]");
        }
        if (file.process_job || file.child_events)
        {
            return target.assign(file.process_job ? "anon_inode:[process-job]" : "anon_inode:[child-events]");
        }
        if (file.terminal_origin != fs::TerminalNodeKind::none)
        {
            out.inode = fs::terminal_inode(file.terminal_origin, file.pty_endpoint ? file.pty_endpoint.slot : 0);
        }
        if (file.terminal_origin == fs::TerminalNodeKind::controlling)
        {
            return target.assign("/dev/tty");
        }
        if (file.pty_endpoint)
        {
            if (file.pty_endpoint.side == private_pty::Side::master)
            {
                return target.assign("/dev/ptmx");
            }
            static_cast<void>(target.assign("/dev/pts/"));
            append_number(target, file.pty_endpoint.slot);
            return {};
        }
        if (file.console || file.input_console)
        {
            return target.assign("/dev/console");
        }
        if (unix_socket(file) || file.route.socket || file.native_udp_handle || file.native_tcp_handle)
        {
            out.inode = socket_inode_base + slot.description;
            static_cast<void>(target.assign("socket:["));
        }
        else if (file.pipe != invalid_description)
        {
            auto info = scheduler.pipe_readiness(file.pipe);
            if (!info)
            {
                return info.status();
            }
            out.inode = info.value().inode;
            static_cast<void>(target.assign("pipe:["));
        }
        else
        {
            return target.assign("anon_inode:[file]");
        }
        append_number(target, out.inode);
        return target.append(']');
    }

    static bool tcp(Kernel& kernel, const OpenFileDescription& file, bool ipv6, fs::ProcSocket& out)
    {
        auto& tcp = kernel.native_tcp();
        const auto* stream = tcp.find(file.native_tcp_handle);
        if (!stream || !stream->endpoint || stream->local.address.v6() != ipv6)
        {
            return false;
        }
        out.uid = stream->uid;
        if (stream->endpoint->kind == net::tcp::HandleKind::listener)
        {
            out.state = 10;
            address(out.local, stream->local.address);
            out.port = stream->local.port;
            if (auto ready = tcp.endpoints().readiness(*stream->endpoint); ready)
            {
                out.rx = ready.value().accept_count;
            }
            return true;
        }
        auto result = tcp.endpoints().state(*stream->endpoint);
        if (!result)
        {
            return false;
        }
        const auto& state = result.value();
        address(out.local, state.local.address);
        address(out.peer, state.peer.address);
        out.port = state.local.port;
        out.remote = state.peer.port;
        constexpr std::array<u8, 11> codes{7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6};
        out.state = codes[static_cast<usize>(state.transport.state)];
        out.rx = state.transport.receive_buffered;
        out.tx = state.transport.send_buffered;
        out.retransmits = state.transport.retransmissions;
        return true;
    }

    static bool udp(Kernel& kernel, const OpenFileDescription& file, fs::ProcSocket& out)
    {
        const auto& udp = kernel.native_udp();
        const auto* socket = udp.find(file.native_udp_handle);
        if (!socket || !socket->bound || !socket->address.v4())
        {
            return false;
        }
        out.uid = udp.owners_[socket->owner].uid;
        out.state = socket->associated ? 1 : 7;
        address(out.local, socket->address);
        out.port = socket->port;
        if (socket->associated)
        {
            address(out.peer, socket->peer_address);
            out.remote = socket->peer_port;
        }
        for (usize i = 0; i < socket->count; ++i)
        {
            out.rx += udp.messages_[socket->queue[(socket->head + i) % udp.burst_capacity]].size;
        }
        return true;
    }

public:
    static Result<i32> descriptor(void* context, u64 pid, i32 start, fs::ProcDescriptor& out)
    {
        auto& kernel = kernel_of(context);
        auto& scheduler = kernel.scheduler();
        const auto reader = reader_ids(kernel);
        const bool self = scheduler.current_pid() == pid;
        auto pin = scheduler.pin(pid);
        if (!pin)
        {
            return Status::no_process("process ended");
        }
        auto& resources = pin->resources();
        i32 fd;
        {
            const FilesLock::Lock::Guard files(resources.files_lock.lock());
            {
                const TaskGuard task{*pin.slot()};
                if (pin->departed() || pin.slot()->transition == GroupTransition::exit)
                {
                    return Status::no_process("descriptor table retired");
                }
                if (!private_links(self, reader, *pin.get()))
                {
                    return Status::denied("private descriptor table");
                }
            }
            fd = resources.files.next_open(start);
            if (fd < 0)
            {
                return i32{-1};
            }
            if (auto status = describe_file(scheduler, *resources.files.entry(fd), out); !status)
            {
                return status;
            }
        }
        if (out.pid)
        {
            out.reaped = !scheduler.pin(out.pid);
        }
        if (out.clock >= 0 && out.remaining)
        {
            auto sample = arch::realtime_sample();
            if (!sample && out.wall)
            {
                return sample.status();
            }
            const auto mono = arch::monotonic_nanoseconds();
            if (!mono && !out.wall)
            {
                return mono.status();
            }
            const auto now = out.wall ? static_cast<u64>(sample.value().value.seconds) * 1000000000
                                            + sample.value().value.nanoseconds
                                      : mono.value();
            sched::TimerfdObject timer{.next = out.remaining, .interval = out.interval, .expirations = out.timer_ticks};
            timer.expire(now);
            out.timer_ticks = timer.expirations;
            out.remaining = timer.next ? timer.next - now : 0;
        }
        return fd;
    }

    static Result<u32> watch(void* context, u64 pid, i32 fd, u64 installation, u32 cursor, fs::ProcWatch& out)
    {
        auto& kernel = kernel_of(context);
        auto& scheduler = kernel.scheduler();
        const auto reader = reader_ids(kernel);
        const bool self = scheduler.current_pid() == pid;
        auto pin = scheduler.pin(pid);
        if (!pin)
        {
            return Status::no_process("process ended");
        }
        auto& resources = pin->resources();
        const FilesLock::Lock::Guard files(resources.files_lock.lock());
        {
            const TaskGuard task{*pin.slot()};
            if (pin->departed() || pin.slot()->transition == GroupTransition::exit)
            {
                return Status::no_process("watch retired");
            }
            if (!private_links(self, reader, *pin.get()))
            {
                return Status::denied("private watch");
            }
        }
        const auto* slot = resources.files.entry(fd);
        if (!slot || !slot->used || !slot->open || slot->installation != installation)
        {
            return Status::not_found("watch closed");
        }
        const OfdTableLock::Guard table(scheduler.ofd_table_);
        const auto handle = slot->open->desktop;
        if (handle.kind == DesktopKind::inotify)
        {
            const fs::notify::Lock::Guard lock(fs::notify::lock);
            const auto* object = fs::notify::lookup(handle);
            u32 index = 0;
            for (auto* page = object ? object->marks : nullptr; page; page = page->next)
            {
                for (const auto& mark : page->marks)
                {
                    if (++index > cursor && mark.owner == object)
                    {
                        out = {mark.wd, mark.mask, 0, mark.numbered ? mark.key.inode : 0};
                        return index;
                    }
                }
            }
            return u32{0};
        }
        const auto* object = scheduler.desktop_objects_.epoll(handle);
        for (auto index = cursor; object && index < max_epoll_entries; ++index)
        {
            if (const auto* node = object->at(index))
            {
                const auto& entry = node->entry;
                out = {entry.fd, entry.events, entry.data};
                if (const auto* target = scheduler.open_description(entry.description))
                {
                    out.position = __atomic_load_n(&target->offset, __ATOMIC_RELAXED);
                    out.inode =
                        target->desktop || target->module_file ? fs::anonymous_module_file_inode : target->proc_inode;
                }
                return index + 1;
            }
        }
        return u32{0};
    }

    static Result<u32> socket(void* context, std::string_view type, u32 cursor, fs::ProcSocket& out)
    {
        auto& kernel = kernel_of(context);
        auto& scheduler = kernel.scheduler();
        std::optional<net::ServiceScope> service;
        if (type != "unix")
        {
            service.emplace();
        }
        while (cursor < max_open_descriptions)
        {
            const OfdTableLock::Guard table(scheduler.ofd_table_);
            // Drop the spin lock even when the description table is sparse.
            for (usize n = 0; n < 32 && cursor < max_open_descriptions; ++n)
            {
                const auto id = static_cast<u16>(cursor++);
                const auto* open = scheduler.open_description(id);
                if (!open || !open->references || open->reservation)
                {
                    continue;
                }
                if (type == "unix" && unix_socket(*open))
                {
                    out.state = 3;
                    out.datagram = open->unix_datagram;
                    if (const auto* endpoint = scheduler.unix_endpoint(id))
                    {
                        out.path = endpoint->local_name;
                        out.listening = endpoint->state == SchedulerState::UnixEndpointState::listening;
                        out.state = endpoint->state == SchedulerState::UnixEndpointState::connected ? 3 : 1;
                    }
                }
                else if (type == "udp" && open->native_udp_handle)
                {
                    if (!udp(kernel, *open, out))
                    {
                        continue;
                    }
                }
                else if ((type == "tcp" || type == "tcp6") && open->native_tcp_handle)
                {
                    if (!tcp(kernel, *open, type == "tcp6", out))
                    {
                        continue;
                    }
                }
                else
                {
                    continue;
                }
                out.inode = socket_inode_base + id;
                out.references = open->references;
                return cursor;
            }
        }
        return u32{0};
    }
};

constinit fs::ProcFileSystem kernel_procfs;

fs::ProcSource kernel_proc_source(Kernel& kernel)
{
    return {
        .context = &kernel,
        .pids = list_pids,
        .process = [](void* context, u64 pid, fs::ProcProcess& out) { return describe(context, pid, out); },
        .system = describe_system,
        .self = current,
        .descriptor = sched::ProcObserver::descriptor,
        .executable = executable_path,
        .task = [](void* context, u64 pid, u64 after, fs::ProcProcess& out)
        { return describe(context, pid, out, after); },
        .detail = process_detail,
        .random = [](void* context, std::span<std::byte> bytes) { return kernel_of(context).posix().getrandom(bytes); },
        .machine = kernel.arch().name(),
        .adjust = adjust_oom,
        .sample = [](void* context, u64 pid, fs::ProcProcess& out, fs::ProcSample what)
        { return describe(context, pid, out, {}, what); },
        .cwd = working_path,
        .watch = sched::ProcObserver::watch,
        .mount = [](void* context, u32 slot, fs::MountSnapshot& out)
        { return kernel_of(context).vfs().mount_snapshot(slot, out); },
        .socket = sched::ProcObserver::socket,
        .interface = interface,
        .hostname = [](void* context) { return kernel_of(context).posix().hostname(); },
        .interrupt = [](void* context, u16 vector, std::span<u64> counts)
        { return kernel_of(context).interrupts().sample(vector, counts); },
        .page_size = arch::execution::page_size,
        .ipv6_conf = ipv6_conf
    };
}
} // namespace ok

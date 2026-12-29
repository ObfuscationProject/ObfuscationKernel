// The kernel's side of procfs (ok/fs/procfs.hpp). Reads hold the kernel lock
// (Node::concurrent_io is false), but path walks, stat and directory listings
// run without it. The table protects lineage, task protects thread state
// and mm protects the command and mapping count.
#include "../smp/cpu_time.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/core/kernel.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/smp/hotplug.hpp"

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
        out.resident_pages += !page.deferred;
    }
}

bool describe(void* context, u64 pid, fs::ProcProcess& out, std::optional<u64> after = {})
{
    auto& scheduler = kernel_of(context).scheduler();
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
            if (!pin.slot()->names(pid))
            {
                return false;
            }
            const sched::TaskGuard task{*pin.slot()};
            const auto* process = pin.get();
            out = {
                .pid = process->pid(),
                .parent = process->parent_pid(),
                .group = process->process_group_id(),
                .session = process->session_id(),
                .state = state_of(*process),
                .kernel = process->execution() == sched::ProcessExecution::kernel_thread,
                .credentials = process->credentials()
            };
            static_cast<void>(out.name.assign(process->shown_name()));
            out.threads = static_cast<u32>(process->live_count());
            out.nice = process->leader().nice;
            out.processor = static_cast<u32>(process->last_cpu());
            out.cpu_ns = scheduler.process_cpu_ns(*process);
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
                out.cpu_ns = next->cpu_ns;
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
    if (const auto sample = arch::realtime_sample(); sample)
    {
        out.uptime_ns = sample.value().monotonic.nanoseconds;
        const auto wall = sample.value().value;
        // The two clocks need not cross a second together.
        const auto seconds = static_cast<i64>(out.uptime_ns / time::nanoseconds_per_second);
        const bool borrow = wall.nanoseconds < out.uptime_ns % time::nanoseconds_per_second;
        if (wall.seconds > seconds)
        {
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
    {
        const TaskTableHold table{scheduler};
        out.created_processes = scheduler.created_processes();
        for (const auto& process : scheduler.processes())
        {
            ++out.processes;
            if (const auto pin = scheduler.pin(process.pid()))
            {
                const sched::TaskGuard task{*pin.slot()};
                out.running += state_of(process) == 'R';
            }
            if (process.pid() > out.last_pid)
            {
                out.last_pid = process.pid();
            }
        }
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

bool private_links(bool self, user::Credentials reader, user::Credentials ids)
{
    return self || !reader.euid
           || (reader.euid == ids.uid && ids.euid == ids.uid && ids.suid == ids.uid && reader.egid == ids.gid
               && ids.egid == ids.gid && ids.sgid == ids.gid);
}

Result<PathString> executable_path(void* context, u64 pid)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    const auto reader = kernel.posix().user_credentials();
    const bool self = scheduler.current_pid() == pid;
    auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return Status::not_found("process ended");
    }
    const sched::AddressSpaceGate::Hold mm{pin->resources().mm};
    const sched::TaskGuard task{*pin.slot()};
    if (!private_links(self, reader, pin->credentials()))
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

Result<i32> descriptor(void* context, u64 pid, i32 start, FixedString<96>& target)
{
    auto& kernel = kernel_of(context);
    auto& scheduler = kernel.scheduler();
    auto pin = scheduler.pin(pid);
    if (!pin)
    {
        return Status::no_process("process ended");
    }
    const auto reader = kernel.posix().user_credentials();
    const auto self = scheduler.current_pid();
    auto& resources = pin->resources();
    const sched::FilesLock::Lock::Guard files(resources.files_lock.lock());
    {
        const sched::TaskGuard task{*pin.slot()};
        if (!private_links(self == pid, reader, pin->credentials()))
        {
            return Status::denied("private descriptor table");
        }
    }
    const auto fd = resources.files.next_open(start);
    if (fd < 0)
    {
        return i32{-1};
    }
    const auto* file = scheduler.referenced_description(resources.files.entry(fd)->description);
    if (!file)
    {
        return Status::not_found("description retired");
    }
    if (!file->path.empty())
    {
        target = file->path;
    }
    else if (file->node)
    {
        static_cast<void>(target.assign("(path too long)"));
    }
    else if (file->pid_target)
    {
        static_cast<void>(target.assign("anon_inode:[pidfd]"));
    }
    else if (file->console)
    {
        static_cast<void>(target.assign("/dev/console"));
    }
    else if (
        file->pipe != sched::invalid_description || file->unix_endpoint || file->native_udp_handle
        || file->native_tcp_handle
    )
    {
        const bool pipe = file->pipe != sched::invalid_description
                          && file->unix_write_pipe == sched::invalid_description && !file->unix_endpoint;
        static_cast<void>(target.assign(pipe ? "pipe:[" : "socket:["));
        u32 id = pipe ? file->pipe : file->slot_id;
        char digits[10];
        usize n = 0;
        do
        {
            digits[n++] = static_cast<char>('0' + id % 10);
        } while ((id /= 10));
        while (n)
        {
            static_cast<void>(target.append(digits[--n]));
        }
        static_cast<void>(target.append(']'));
    }
    else
    {
        static_cast<void>(target.assign("anon_inode:[file]"));
    }
    return fd;
}

u64 current(void* context)
{
    return kernel_of(context).scheduler().current_pid();
}
} // namespace

constinit fs::ProcFileSystem kernel_procfs;

fs::ProcSource kernel_proc_source(Kernel& kernel)
{
    return {
        .context = &kernel,
        .pids = list_pids,
        .process = [](void* context, u64 pid, fs::ProcProcess& out) { return describe(context, pid, out); },
        .system = describe_system,
        .self = current,
        .descriptor = descriptor,
        .executable = executable_path,
        .task = [](void* context, u64 pid, u64 after, fs::ProcProcess& out)
        { return describe(context, pid, out, after); }
    };
}
} // namespace ok

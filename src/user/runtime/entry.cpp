// Native start/step loop, user entry and syscall dispatch.
#include "../../domain/boot.hpp"
#include "../../fs/path_metrics.hpp"
#include "../../interrupt/housekeeping.hpp"
#include "../futex_word.hpp"
#include "deadline_service.hpp"
#include "dispatch_policy.hpp"
#include "file_io.hpp"
#include "immediate_poll.hpp"
#include "io_accounting.hpp"
#include "linux_fault.hpp"
#include "linux_rseq.hpp"
#include "linux_time.hpp"
#include "linux_xattr.hpp"
#include "mqueue_abi.hpp"
#include "ok/audio/node.hpp"
#include "ok/event/node.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/memory/task_runs.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/hotplug.hpp"
#include "private.hpp"
#include "step_lock.hpp"
#include "sysv.hpp"

extern "C" ok::Status ok_boot_filesystem(ok::fs::VirtualFileSystem&) __attribute__((weak));
extern "C" ok::Status ok_boot_entropy(ok::posix::PosixService&) __attribute__((weak));

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
SharedNativeCapture<lu::configured_native_profile()> shared_capture{entry_stacks};

// The extra byte distinguishes an oversized pipe write. A parked call
// retains its own request, never this dispatch buffer.
struct TransferBuffer
{
    std::atomic_flag busy{};
    alignas(16) std::array<std::byte, sched::pipe_capacity + 1> bytes{};
};

constinit std::array<TransferBuffer, 32> transfer_buffers{};

struct TransferLease
{
    TransferBuffer* slot{};

    std::span<std::byte> acquire()
    {
        for (auto& candidate : transfer_buffers)
        {
            if (!candidate.busy.test_and_set(std::memory_order_acquire))
            {
                slot = &candidate;
                return slot->bytes;
            }
        }
        return {};
    }

    ~TransferLease()
    {
        if (slot)
        {
            slot->busy.clear(std::memory_order_release);
        }
    }
};
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
memory::TaskRuns stack_runs;

Status trim_wait_pages()
{
    Status result{};
    const auto trim = [&](auto& pool)
    {
        if (auto status = pool.trim_empty_pages(); !status && result)
        {
            result = status;
        }
    };
    trim(poll_objects);
    trim(futex_objects);
    trim(pipe_read_objects);
    trim(pipe_write_objects);
    trim(pty_wait_objects);
    trim(child_wait_objects);
    trim(native_udp_receive_objects);
    trim(linux_udp_receive_objects);
    return result;
}

void process_columns(auto visit)
{
    visit(file_io::requests.rows);
    visit(file_io::active.rows);
    visit(lock_waits.rows);
#ifdef OK_PRIVATE_POLL_MASK
    visit(private_signal_actions);
    visit(jobctl_owed);
#endif
}

void lease_fields(auto visit)
{
    visit(rseq::registrations);
    syscall_origins.fields(visit);
    vfs_continuations.fields(visit);
    shared_capture.fields(visit);
#ifdef OK_PRIVATE_POLL_MASK
    poll_signal_masks.fields(visit);
    signal_waits.fields(visit);
    visit(private_signal_queues);
    visit(private_signal_altstacks);
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    visit(private_mips_states);
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    visit(private_n64_states);
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
    visit(private_ppc_states);
#endif
}

// Publication words remain addressable during concurrent channel sweeps.
void lease_indexes(auto visit)
{
    visit(smp::hotplug::writer_records);
    visit(stranded_entry_stacks);
    visit(pipe_slots);
    visit(futex_waits);
    visit(poll_waits);
    visit(pty_waits);
    visit(child_waits);
    visit(native_udp_receive_waits);
    linux_udp_receive_store.fields(visit);
}

Status start_stacks(Kernel& kernel)
{
    auto& frames = kernel.memory().frames();
    if (auto status = stack_runs.bind(frames, frames.free_frames()); !status)
    {
        return status;
    }
    stack_runs.set_trim(trim_wait_pages);
    lease_fields([](auto& field) { field.bind(entry_stacks.fields()); });
    lease_indexes([](auto& field) { field.bind(entry_stacks.indexes()); });
    return entry_stacks.activate_runs(
        stack_runs,
        [](uptr base) { lease_fields([&](auto& field) { field.construct(base); }); },
        [](uptr base) { lease_indexes([&](auto& field) { field.construct(base); }); }
    );
}
#else
Status start_stacks(Kernel&)
{
    return entry_stacks.activate(entry_stack_arena);
}
#endif
} // namespace

#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
Status bind_process_columns(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    auto& frames = kernel.memory().frames();
    if (auto status = quarantined_spaces.bind(frames); !status)
    {
        return status;
    }
    auto& rows = scheduler.process_fields();
    process_columns([&](auto& field) { field.bind(rows); });
#ifdef OK_PRIVATE_POLL_MASK
    bind_timer_fields(rows);
#endif
    scheduler.set_process_fields(
        [](uptr base, usize owners) -> Status
        {
            if (auto status = prepare_retirement(owners); !status)
            {
                return status;
            }
            process_columns([&](auto& field) { field.construct(base); });
#ifdef OK_PRIVATE_POLL_MASK
            construct_timer_fields(base);
#endif
            return {};
        },
        trim_wait_pages
    );
    return {};
}
#endif

constinit std::array<EntryCpu, smp::max_cpus> entry_cpus{};

void count_entry(std::atomic<uptr> EntryCpu::* counter)
{
    if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
    {
        smp::detail::owner_add(entry_cpus[cpu].*counter);
    }
}

u64 entry_total(std::atomic<uptr> EntryCpu::* counter)
{
    u64 total = 0;
    for (const auto& cpu : entry_cpus)
    {
        total += (cpu.*counter).load(std::memory_order_relaxed);
    }
    return total;
}

u64 entry_total()
{
    return entry_total(&EntryCpu::syscalls) + entry_total(&EntryCpu::timers) + entry_total(&EntryCpu::interrupts)
           + entry_total(&EntryCpu::faults) + entry_total(&EntryCpu::rejections);
}

namespace
{
using Candidate = sched::ThreadRef;
} // namespace

usize file_request_count()
{
    usize count{};
    for (const auto& row : file_io::active.rows)
    {
        for (const auto& published : row)
        {
            count += published.load(std::memory_order_acquire);
        }
    }
    return count;
}

// The process is quiesced. A successful exec must not replace a buffer
// mapping between slices. Arm before thawing its siblings.
Status wait_for_file_requests(sched::SchedulerState& scheduler, sched::ProcessControlBlock& process, bool& complete)
{
    const file_io::Lock::Guard guard(file_io::lock);
    for (auto& request : file_io::requests.block(process.process_slot()))
    {
        if (request.caller.pid == process.pid() && request.admitted)
        {
            sched::WaitTicket ticket{};
            const auto status = file_io::wait_for(scheduler, request, ticket);
            if (status)
            {
                file_io::exec_drain[process.process_slot()] = true;
                complete = false;
            }
            else
            {
                file_io::end_drain(scheduler, process);
            }
            return status;
        }
    }
    file_io::end_drain(scheduler, process);
    return {};
}

void interrupt_file_wait(Kernel& kernel, sched::ThreadControlBlock& thread, sched::WaitTicket ticket)
{
    auto& scheduler = kernel.scheduler();
    auto* process = scheduler.find(thread.owner);
    if (process)
    {
        auto& file = file_io::requests[process->thread_index(thread)];
        if (file.caller.tid == thread.tid && file.stream_wait != sched::ThreadWaitReason::none && file.ticket == ticket)
        {
            file_io::release(scheduler, file);
        }
    }
}

void cancel_file_requests(Kernel& kernel, sched::ProcessId pid)
{
    auto& scheduler = kernel.scheduler();
    auto* process = scheduler.find(pid);
    if (!process)
    {
        return;
    }
    file_io::end_drain(scheduler, *process);
    file_io::stops[process->process_slot()].store(0, std::memory_order_release);
    for (auto& request : file_io::requests.block(process->process_slot()))
    {
        if (request.caller.pid != pid)
        {
            continue;
        }
        if (request.ticket.thread)
        {
            static_cast<void>(scheduler.complete_wait(request.ticket, sched::WaitCompletion::cancelled));
        }
        file_io::release(scheduler, request);
    }
}

struct RuntimeStepGuard
{
    smp::CpuId cpu{smp::current_cpu()};

    bool file_slice{};

    RuntimeStepGuard()
    {
        runtime_step_active[cpu].store(true, std::memory_order_seq_cst);
    }

    ~RuntimeStepGuard()
    {
        end_user_timer();
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_FILE_IRQ_MODEL)
        // Provider, binding and step guards have unwound.
        if (file_slice)
        {
            interrupt::service_slice_interrupts();
        }
#endif
        flush_emit();
#if defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_SMP_START)
        interrupt::finish_step(runtime_step_active[cpu], steps_closed);
#else
        runtime_step_active[cpu].store(false, std::memory_order_release);
#endif
    }
};

namespace
{
Status drain_console_ingress()
{
    if (ok_platform_console_poll == nullptr)
    {
#if defined(OK_KERNEL_FREESTANDING)
        return Status::unsupported("console ingress flush requires its platform reader");
#else
        return {}; // Hosted models have no external UART ingress.
#endif
    }
    for (usize count = 0; count < 1024; ++count)
    {
        if (ok_platform_console_poll() < 0)
        {
            return {};
        }
    }
    return Status::io_error("console ingress did not become quiescent");
}
} // namespace

namespace
{
// Only this boundary accepts untrusted user pointers. The existing syscall
// table receives kernel-owned buffers; calls without a complete marshaller are
// deliberately unavailable to native programs. `free`: a newly trapped call
// of an unlocked row (WP6, WP7a), dispatched without the kernel lock: it owns
// no continuation (its route checked), so the wait tables' resumes are not
// consulted, and the builtin table serves it through its direct handlers.
i64 dispatch(Kernel& kernel, sched::ProcessId pid, hw::Syscall call, bool& complete, bool free = false)
{
    auto* process = kernel.scheduler().find(pid);
    auto* caller = kernel.scheduler().current_thread();
    if (!process || !caller || caller->owner != pid || caller->state != sched::ProcessState::running)
    {
        return -22;
    }
    const auto calling_tid = caller->tid;
    using N = syscall::Number;
    // Kernel-table handlers take trusted arguments. Neither has a user ABI.
    if (call.number == static_cast<uptr>(N::ok_debug) || call.number == static_cast<uptr>(N::load_module))
    {
        return -OK_ENOSYS;
    }
    if (free)
    {
        // Answered here rather than through the builtin table, whose
        // dispatch is a kernel-lock path.
        if (call.number == static_cast<uptr>(N::getpid))
        {
            return static_cast<i64>(kernel.posix().getpid());
        }
        if (call.number == static_cast<uptr>(N::gettid))
        {
            return static_cast<i64>(kernel.posix().gettid());
        }
        if (call.number == static_cast<uptr>(N::sched_yield))
        {
            return 0;
        }
        // Lineage reads (WP7b): under the task table, which every lineage
        // writer (fork, setpgid, setsid, reparent, reap) holds for its change.
        const auto number = static_cast<N>(call.number);
        if (number == N::getppid || number == N::getpgid || number == N::getpgrp || number == N::getsid)
        {
            auto& table = kernel.scheduler().task_table_lock();
            const bool taken = !table.owned_by_current_cpu();
            if (taken)
            {
                table.lock();
            }
            Result<sched::ProcessId> answer =
                number == N::getppid ? Result<sched::ProcessId>(kernel.posix().getppid())
                : number == N::getsid
                    ? kernel.posix().getsid(static_cast<i32>(call.arguments[0]))
                    : kernel.posix().getpgid(number == N::getpgrp ? 0 : static_cast<i32>(call.arguments[0]));
            if (taken)
            {
                table.unlock();
            }
            return answer ? static_cast<i64>(answer.value()) : error(answer.status());
        }
        // The caller's own ids, one word each (a sibling's setuid replaces
        // them word by word under the kernel lock).
        using W = sched::ProcessControlBlock::CredentialWord;
        if (number == N::getuid)
        {
            return process->credential_word(W::uid);
        }
        if (number == N::geteuid)
        {
            return process->credential_word(W::euid);
        }
        if (number == N::getgid)
        {
            return process->credential_word(W::gid);
        }
        if (number == N::getegid)
        {
            return process->credential_word(W::egid);
        }
        // The native signal calls (WP7b): native processes keep no signal mask
        // (the table answers rt_sigprocmask with a no-op success), and
        // rt_sigaction is native_signal_action below, under the signal gate.
        if (number == N::rt_sigprocmask)
        {
            return 0;
        }
#ifndef OK_PRIVATE_POLL_MASK
        if (number == N::rt_sigaction)
        {
            return 0;
        }
#endif
    }
    if (!free)
    {
        if (const auto object = thread_wait_object(pty_waits, *caller); object.pool)
        {
            return resume_pty_io(kernel, *process, object, complete);
        }
        if (const auto object = linux_udp_receive_object(*caller); object.pool)
        {
            complete = false;
            if (auto status = resume_linux_udp_receive(kernel, *process, *caller, object); !status)
            {
                static_cast<void>(linux_udp_receive_invariant(status));
            }
            return 0; // The captured owner alone publishes or remains pending.
        }
        if (const auto object = native_udp_receive_object(*caller); object.pool)
        {
            return resume_native_udp_receive(kernel, *process, object, complete);
        }
        if (const auto object = thread_wait_object(child_waits, *caller); object.pool)
        {
            return resume_child_wait(kernel, *process, object, complete);
        }
        const auto pipe = pipe_continuation(*caller);
        if (const auto object = pipe.object; object.pool && !pipe.writing)
        {
            auto saved = pipe_read_objects.resolve(object);
            if (!saved)
            {
                runtime_failure = saved.status();
                return error(saved.status());
            }
            if (kernel.scheduler().observe_wait(
                    *process,
                    *caller,
                    saved.value()->ticket,
                    sched::ThreadWaitReason::pipe_read,
                    saved.value()->pipe
                ))
            {
                return resume_pipe_read(kernel, *process, object, complete);
            }
            cancel_pipe_read(kernel, object);
        }
        else if (object.pool)
        {
            return resume_pipe_write(kernel, *process, object, complete);
        }
    }
    // Blocking may clear the current CPU slot; retain identity rather than
    // consulting the first TCB or the post-block current-thread accessor.
    auto blocked_caller = [&]
    {
        const auto* thread = kernel.scheduler().find_thread(pid, calling_tid);
        return thread && kernel.scheduler().wait_snapshot(*process, *thread).active;
    };
    auto& space = process->resources().native_space;
    const auto number = static_cast<N>(call.number);
    const auto& a = call.arguments;
    if (number >= N::job_create && number <= N::job_query)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        if (a[3] || a[4] || a[5] || (number != N::job_query && a[2])
            || ((number == N::job_create || number == N::job_fork) && a[1]))
        {
            return -22;
        }
        auto& scheduler = kernel.scheduler();
        if (number == N::job_create)
        {
            if (a[0] > OK_JOB_KILL_ON_CLOSE)
            {
                return -22;
            }
            auto fd = scheduler.create_job(pid, a[0] != 0);
            return fd ? static_cast<i64>(fd.value()) : error(fd.status());
        }
        if (a[0] >= sched::max_process_fds)
        {
            return -9;
        }
        const auto fd = static_cast<i32>(a[0]);
        if (number == N::job_fork)
        {
            // Keep this exact job through VM preparation and the final admission check.
            auto control = scheduler.pin_descriptor(process->resources(), fd, true);
            if (!control || !control->process_job)
            {
                return -9;
            }
            return fork_process(kernel, pid, process, calling_tid, complete, &control);
        }
        if (number == N::job_signal)
        {
            if (!sched::job_signal_supported(a[1]))
            {
                return -22;
            }
#ifndef OK_PRIVATE_POLL_MASK
            if (a[1] != OK_SIGKILL)
            {
                return -95;
            }
#endif
            auto status = scheduler.signal_job(pid, fd, static_cast<u32>(a[1]));
            return status ? 0 : error(status);
        }
        if (a[2] != sizeof(ok_job_info))
        {
            return -22;
        }
        auto result = scheduler.job_status(pid, fd);
        if (!result)
        {
            return error(result.status());
        }
        const auto state = result.value();
        const ok_job_info info{
            state.live,
            (state.kill_on_close ? OK_JOB_KILL_ON_CLOSE : 0U) | (state.sealed ? OK_JOB_SEALED : 0U)
                | (state.sending ? OK_JOB_SENDING : 0U)
        };
        return uaccess::copy_to_user(space, a[1], &info, sizeof(info)) ? 0 : -14;
    }
    if (number == N::child_events)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        if (a[0] || a[1] || a[2] || a[3] || a[4] || a[5])
        {
            return -22;
        }
        auto fd = kernel.scheduler().create_child_events(pid);
        return fd ? static_cast<i64>(fd.value()) : error(fd.status());
    }
    if (number == N::pty_pair)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        auto result = native_pty::create<std::endian::native == std::endian::big>(
            a,
            [&](uptr output, usize size) { return uaccess::user_range(space, output, size, true); },
            [&](u32 flags) { return kernel.scheduler().prepare_pty_pair(pid, flags); },
            [&](uptr output, std::span<const u8> bytes)
            { return uaccess::copy_to_user(space, output, bytes.data(), bytes.size()); },
            [](sched::PreparedPtyPair& operation) noexcept { operation.publish_checked(); },
            [&](Status failure)
            {
                if (runtime_failure)
                {
                    runtime_failure = failure;
                }
            }
        );
        return result ? static_cast<i64>(result.value()) : error(result.status());
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (number == N::rt_sigaction && process->resources().personality == Personality::native)
    {
        return native_signal_action(kernel, *process, a);
    }
#endif
    if (number == N::sched_getaffinity)
    {
        return sched_affinity_get(kernel, pid, a[0], a[1], a[2]);
    }
    if (number == N::sched_setaffinity)
    {
        return sched_affinity_set(kernel, pid, a[0], a[1], a[2]);
    }
    if (number == N::getcpu)
    {
        return cpu_number(kernel, pid, a[0], a[1]);
    }
    if (number == N::ioctl)
    {
        i64 result{};
        if (module_file_ioctl(kernel, *process, a, complete, result))
        {
            return result;
        }
        if (display_ioctl(kernel, *process, a, complete, result))
        {
            return result;
        }
        return tty_terminal_control(kernel, *process, a, complete);
    }
    if (!free && caller->console_wait_epoch && !kernel.scheduler().console_authorized(pid, caller->console_wait_epoch))
    {
        caller->console_wait_epoch = 0;
        return -13;
    }
    if (const auto operation = native_metadata::select(number))
    {
        return native_metadata::dispatch(
            process->resources().personality == Personality::native,
            *operation,
            a,
            [&](uptr address, PathString& path)
            {
                return native_metadata::copy_path(
                    address,
                    path,
                    [&](uptr byte, char& value) { return uaccess::copy_from_user(space, &value, byte, 1); }
                );
            },
            [&](native_metadata::Request request, std::string_view path) -> fs::ModeChangeResult
            {
                if (request.ownership)
                {
                    return request.direct_fd
                               ? kernel.posix().change_owner_fd(request.fd, request.uid, request.gid)
                               : kernel.posix()
                                     .change_owner_at(request.fd, path, request.uid, request.gid, request.flags);
                }
                return request.direct_fd ? kernel.posix().change_mode_fd(request.fd, request.mode)
                                         : kernel.posix().change_mode_at(request.fd, path, request.mode, request.flags);
            }
        );
    }
    if (number == N::mount_info)
    {
        return native_mount_info::dispatch(
            process->resources().personality == Personality::native,
            a,
            [&](u32 slot, fs::MountSnapshot& snapshot) { return kernel.vfs().mount_snapshot(slot, snapshot); },
            [&](uptr address, usize bytes) { return uaccess::user_range(space, address, bytes, true); },
            [&](uptr address, std::span<const u8> bytes)
            { return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()); }
        );
    }
    // Per-process memory quotas; other resources keep the static service table.
    if ((number == N::getrlimit || number == N::prlimit64) && process->resources().personality == Personality::native)
    {
        if (auto* limit = process->resources().limits.find(number == N::prlimit64 ? a[1] : a[0]))
        {
            const bool prlimit = number == N::prlimit64, set = prlimit && a[2];
            const uptr previous = prlimit ? a[3] : a[1];
            sched::ResourceLimit requested{}, saved = *limit;
            if (prlimit && a[0] && a[0] != static_cast<uptr>(pid))
            {
                return -3; // Only the caller's own limits.
            }
            if (!prlimit && !previous)
            {
                return -14;
            }
            if (set && !uaccess::copy_from_user(space, &requested, a[2], sizeof(requested)))
            {
                return -14;
            }
            if (previous && !uaccess::copy_to_user(space, previous, &saved, sizeof(saved)))
            {
                return -14;
            }
            return set ? sched::change_limit(process->resources(), *limit, requested, process->credentials().euid == 0)
                       : 0;
        }
    }
    if (number == N::power_prepare || number == N::power_commit)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        const auto power_error = [](Status status) -> i64
        {
            if (status.code() == StatusCode::denied || status.code() == StatusCode::permission)
            {
                return -1;
            }
            return status.code() == StatusCode::unsupported ? -95 : error(status);
        };
        auto owner = shutdown_caller(kernel);
        if (!owner)
        {
            return power_error(owner.status());
        }
        for (usize index = 1; index < a.size(); ++index)
        {
            if (a[index])
            {
                return -22;
            }
        }
        // Check the complete native word before narrowing on 64-bit profiles.
        if (!a[0] || a[0] > OK_POWER_TOKEN_MAX)
        {
            return -22;
        }
        if (number == N::power_prepare)
        {
            auto issued = prepare_native_power(kernel, static_cast<u32>(a[0]));
#if defined(OK_LOCK_DEBUG)
            // PID1 maps several independent preflight failures to the same reply.
            if (!issued)
            {
                emit("OK_POWER_PREPARE result=refused reason=");
                emit(issued.status().message());
                emit("\n");
            }
#endif
            return issued ? static_cast<i64>(issued.value()) : power_error(issued.status());
        }
        const auto status = commit_native_power(kernel, static_cast<u32>(a[0]));
        return status ? 0 : power_error(status);
    }
    if (number == N::sync_persistent)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        for (usize index = 1; index < a.size(); ++index)
        {
            if (a[index])
            {
                return -22;
            }
        }
        if (a[0] > 0x7fffffffU)
        {
            return -9;
        }
        return file_io::sync(kernel, *process, static_cast<posix::Fd>(a[0]), true, complete);
    }
    if (number == N::console_claim || number == N::console_revoke || number == N::console_flush)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        for (usize index = 1; index < a.size(); ++index)
        {
            if (a[index])
            {
                return -22;
            }
        }
        if (!a[0] || a[0] > sched::native_console_epoch_limit)
        {
            return -22;
        }
        if (number == N::console_claim)
        {
            auto issued = kernel.scheduler().claim_console(a[0]);
            if (!issued)
            {
                return error(issued.status());
            }
            if (auto status = drain_console_ingress(); !status)
            {
                kernel.scheduler().abort_console_input();
                return error(status);
            }
            return issued.value();
        }
        const auto epoch = static_cast<u32>(a[0]);
        auto status = number == N::console_revoke ? kernel.scheduler().revoke_console(epoch)
                                                  : kernel.scheduler().flush_console(epoch);
        if (!status)
        {
            return error(status);
        }
        if (auto drained = drain_console_ingress(); !drained)
        {
            kernel.scheduler().abort_console_input();
            return error(drained);
        }
        return 0;
    }
    if (const auto credential_call = native_credentials::select(number))
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        return native_credentials::dispatch(
            *process,
            *credential_call,
            a,
            [&](uptr address, std::span<const u8> bytes)
            { return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()); }
        );
    }
    const auto unix_operation = native_unix_path_call(call, kernel.scheduler(), *process);
    if (process->resources().personality == Personality::native && unix_operation != lu::UnixPathCall::none)
    {
        return run_unix_path_call(
            kernel.scheduler(),
            *process,
            unix_operation,
            a[0],
            false,
            complete,
            [&](u64& connect_key) -> i64
            {
                return unix_pathname<lu::configured_native_profile(), true>(
                    kernel.posix(),
                    kernel.scheduler(),
                    *process,
                    unix_operation,
                    {a[0], a[1], a[2], a[3], a[4], a[5]},
                    [](std::array<u64, 6> arguments) -> Result<std::array<u64, 6>> { return arguments; },
                    [&](u64 address, std::span<u8> bytes)
                    { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); },
                    [&](u64 address, std::span<const u8> bytes)
                    { return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()); },
                    [&](u64 address, usize length) { return uaccess::user_range(space, address, length, true); },
                    &connect_key
                );
            }
        );
    }
    if (number == N::sendmsg || number == N::recvmsg)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        using C = lu::UnixMessageCodec<lu::configured_native_profile(), true>;
        // The UAPI structs have the target layout only when the compiler's word
        // matches the profile; a hosted model of a 32-bit profile on a 64-bit
        // host decodes the target bytes through the codec alone.
        static_assert(
            sizeof(void*) != C::word_bytes
            || (sizeof(ok_msghdr) == C::header_bytes && sizeof(ok_cmsghdr) == C::cmsg_header_bytes)
        );
        static_assert(
            sizeof(void*) != C::word_bytes
            || (offsetof(ok_msghdr, vectors) == C::vectors_offset && offsetof(ok_msghdr, flags) == C::flags_offset)
        );
        return unix_message<lu::configured_native_profile(), true>(
            kernel.posix(),
            number == N::recvmsg,
            a[0],
            a[1],
            a[2],
            [&](u64 address, std::span<u8> bytes)
            { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); },
            [&](u64 address, std::span<const u8> bytes)
            { return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()); },
            [&](u64 address, usize length) { return uaccess::user_range(space, address, length, true); },
            []() -> Result<sched::UnixName> { return Status::not_found("native messages have no name"); }
        );
    }
    if (number == N::socketpair)
    {
        if (process->resources().personality != Personality::native)
        {
            return -38;
        }
        constexpr u64 allowed = OK_SOCK_STREAM | OK_SOCK_NONBLOCK | OK_SOCK_CLOEXEC;
        if (a[0] != OK_AF_UNIX || (a[1] & ~allowed) || (a[1] & 0xfu) != OK_SOCK_STREAM || a[2])
        {
            return -22;
        }
        auto fds = kernel.posix().unix_socketpair(static_cast<u32>(a[1]) & (posix::o_NONBLOCK | posix::o_CLOEXEC));
        if (!fds)
        {
            return error(fds.status());
        }
        if (!uaccess::copy_to_user(space, a[3], fds.value().data(), sizeof(i32) * 2))
        {
            static_cast<void>(kernel.posix().close(fds.value()[0]));
            static_cast<void>(kernel.posix().close(fds.value()[1]));
            return -14;
        }
        return 0;
    }
    if (number == N::socket || number == N::bind || number == N::sendto || number == N::recvfrom)
    {
        return native_udp_call(kernel, process, caller, space, number, a, complete);
    }
    if (number == N::poll)
    {
        if (a[1] > sched::max_process_fds)
        {
            return -22;
        }
        if (!uaccess::user_range(space, a[0], a[1] * sizeof(ok_pollfd), true))
        {
            return -14;
        }
        sched::FileBuffer<ok_pollfd, sched::descriptor_ceiling, 16> input;
        if (!input.ensure(&page_pool, a[1]))
        {
            return -12;
        }
        std::array<ok_pollfd, 16> chunk{};
        for (usize offset = 0; offset < a[1]; offset += chunk.size())
        {
            const auto n = a[1] - offset < chunk.size() ? a[1] - offset : chunk.size();
            if (!uaccess::copy_from_user(space, chunk.data(), a[0] + offset * sizeof(ok_pollfd), n * sizeof(ok_pollfd)))
            {
                return -14;
            }
            for (usize i = 0; i < n; ++i)
            {
                input[offset + i] = chunk[i];
            }
        }
        const i32 milliseconds = static_cast<i32>(a[2]);
        PollRequest request{};
        request.output = a[0];
        request.input = &input;
        request.input_count = a[1];
        request.immediate = milliseconds == 0;
        request.timed = milliseconds > 0;
        request.timeout = {milliseconds / 1000, (milliseconds % 1000) * 1000000};
        return begin_poll(kernel, pid, request, complete);
    }
    if (number == N::clock_settime)
    {
        if (a[0] != 0)
        {
            return -22;
        }
        ok_timespec requested{};
        if (!uaccess::copy_from_user(space, &requested, a[1], sizeof(requested)))
        {
            return -14;
        }
        auto status = user::set_realtime_checked(
            {requested.seconds, requested.nanoseconds},
            process->credentials(),
            [](time::EpochTime value) { return arch::set_realtime_now(value); }
        );
        if (status)
        {
            kernel.scheduler().timerfd_clock_changed();
        }
        return error(status);
    }
    if (number == N::clock_gettime || number == N::clock_getres)
    {
        if (a[0] > 1)
        {
            return -22;
        }
        if (number == N::clock_getres && a[1] == 0)
        {
            return 0;
        }
        auto now = time::public_clock(static_cast<u32>(a[0]), number == N::clock_getres);
        if (!now)
        {
            return error(now.status());
        }
        const posix::ClockTime result{now.value().seconds, now.value().nanoseconds};
        return uaccess::copy_to_user(space, a[1], &result, sizeof(result)) ? 0 : -14;
    }
    if (number == N::time || number == N::gettimeofday)
    {
        if (number == N::gettimeofday && a[0] == 0)
        {
            return 0;
        }
        auto now = time::public_clock(0);
        if (!now)
        {
            return error(now.status());
        }
        if (number == N::time)
        {
            auto seconds = time::native_time_seconds<sizeof(uptr)>(now.value());
            if (!seconds)
            {
                return error(seconds.status());
            }
            const i64 value = seconds.value();
            if (a[0] && !uaccess::copy_to_user(space, a[0], &value, sizeof(value)))
            {
                return -14;
            }
            return value;
        }
        const ok_timeval result{now.value().seconds, now.value().nanoseconds / 1000};
        return uaccess::copy_to_user(space, a[0], &result, sizeof(result)) ? 0 : -14;
    }
    if (number == N::nanosleep || number == N::clock_nanosleep)
    {
        const bool clock_sleep = number == N::clock_nanosleep;
        if (clock_sleep && (a[0] != 1 || (a[1] & ~uptr{1}) != 0))
        {
            return -22;
        }
        posix::ClockTime request{};
        if (!uaccess::copy_from_user(space, &request, a[clock_sleep ? 2 : 0], sizeof(request)))
        {
            return -14;
        }
        const bool absolute = clock_sleep && a[1] == 1;
        auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return error(now.status());
        }
        return error(begin_sleep(kernel, pid, now.value(), request, absolute, complete));
    }
    if (number == N::brk)
    {
        auto adjusted = native_brk(
            process->resources(),
            a[0],
            process->credential_word(sched::ProcessControlBlock::CredentialWord::euid) == 0
        );
        return adjusted ? static_cast<i64>(adjusted.value()) : error(adjusted.status());
    }
    if (number == N::memfd_create)
    {
        FixedString<256> name;
        if (auto status = string_from_user(space, a[0], name); !status)
        {
            return error(status);
        }
        auto created = kernel.posix().memfd_create(name.view(), static_cast<u32>(a[1]));
        return created ? static_cast<i64>(created.value()) : error(created.status());
    }
    if (number == N::mmap)
    {
        const bool privileged = process->credential_word(sched::ProcessControlBlock::CredentialWord::euid) == 0;
        fs::Node* source = nullptr;
        usize file_size = 0;
        std::optional<sched::PinnedDescription> pinned;
        if ((a[3] & posix::map_ANONYMOUS) == 0)
        {
            const auto fd = static_cast<__INTPTR_TYPE__>(a[4]);
            if (fd < 0 || fd >= static_cast<__INTPTR_TYPE__>(sched::max_process_fds))
            {
                return -9;
            }
            pinned.emplace(kernel.scheduler().pin_descriptor(process->resources(), static_cast<i32>(fd), true));
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(mapping_pins);
#endif
            const auto* description = pinned->get();
            if (!description || !description->used)
            {
                return -9;
            }
            // Route and map the same description across a sibling's close.
            i64 result{};
            if (module_file_mmap(kernel, *process, *pinned, a, complete, result)
                || display_mmap(*process, *pinned, a, result))
            {
                return result;
            }
            if (!description->node && !description->native_shared_file)
            {
                return -9;
            }
            if (!description->readable)
            {
                return -13;
            }
            const auto handle = description->native_shared_file ? description->native_shared_file
                                                                : kernel.vfs().shm_file(description->node);
            if (handle)
            {
                if ((a[3] & posix::map_SHARED) && (a[2] & posix::prot_WRITE) && !description->writable)
                {
                    return -13;
                }
                auto metadata = shared_files.info(handle);
                if (!metadata)
                {
                    return error(metadata.status());
                }
                auto mapped = native_mmap(
                    process->resources(),
                    a[0],
                    a[1],
                    a[2],
                    a[3],
                    a[4],
                    a[5],
                    nullptr,
                    metadata.value().size,
                    handle,
                    description->writable,
                    {},
                    privileged
                );
                return mapped ? static_cast<i64>(mapped.value()) : error(mapped.status());
            }

            auto metadata = description->node->query_metadata();
            if (!metadata)
            {
                return error(metadata.status());
            }
            if (metadata.value().type != fs::NodeType::regular)
            {
                return -19;
            }
            source = description->node;
            file_size = metadata.value().size;
        }
        auto mapped = native_mmap(
            process->resources(),
            a[0],
            a[1],
            a[2],
            a[3],
            a[4],
            a[5],
            source,
            file_size,
            {},
            pinned && pinned->get()->writable,
            source ? kernel.vfs().archive_bytes(source, linked_archive) : std::span<const std::byte>{},
            privileged
        );
        return mapped ? static_cast<i64>(mapped.value()) : error(mapped.status());
    }
    if (number == N::mprotect)
    {
        return error(native_mprotect(process->resources(), a[0], a[1], a[2]));
    }
    if (number == N::munmap)
    {
        return error(native_munmap(process->resources(), a[0], a[1]));
    }
    if (number == N::exit || number == N::exit_group)
    {
        if (number == N::exit && process->resources().personality == Personality::linux)
        {
            retire_native_udp_receives(kernel, pid, calling_tid);
            const auto linux_udp_retired =
                retire_linux_udp_receives(kernel, pid, calling_tid, LinuxUdpReceiveRetirement::thread_exit);
            if (!runtime_failure)
            {
                started = false;
                complete = false;
                return error(runtime_failure);
            }
            if (!linux_udp_retired)
            {
                runtime_failure = linux_udp_retired;
                started = false;
                complete = false;
                return error(linux_udp_retired);
            }
            auto* thread = kernel.scheduler().find_thread(pid, calling_tid);
            for (const auto& entry : futex_waits)
            {
                if (entry.pid == pid && entry.tid == calling_tid)
                {
                    if (auto status = cancel_futex(kernel, entry.object); !status)
                    {
                        complete = false;
                        return error(status);
                    }
                }
            }
            for (const auto& entry : poll_waits)
            {
                if (entry.pid == pid && entry.tid == calling_tid)
                {
                    cancel_poll(kernel, entry.object);
                }
            }
            cancel_pipe_waits(kernel, pid, calling_tid);
            cancel_lock_waits(kernel, pid, calling_tid);
            sysv_cancel(pid, calling_tid);
            cancel_queue_waits(kernel, pid, calling_tid);
            cancel_pty_waits(kernel, pid, calling_tid);
            for (const auto& entry : child_waits)
            {
                if (entry.pid == pid && entry.tid == calling_tid)
                {
                    cancel_child_wait(kernel, entry.object);
                }
            }
            if (auto status = retire_native_thread(*thread); !status)
            {
                runtime_failure = status;
                started = false;
                complete = false;
                return error(status);
            }
            if (!runtime_failure)
            {
                started = false;
                complete = false;
                return error(runtime_failure);
            }
            const auto live = process->live_count();
            static_cast<void>(retire_robust(kernel, *process, thread->tls, thread->tid));
            clear_child_tid(kernel, *process, thread->tls, live > 1);
            if (!runtime_failure)
            {
                started = false;
                complete = false;
                return error(runtime_failure);
            }
#ifdef OK_PRIVATE_POLL_MASK
            if (live > 1)
            {
                notify_parent_death(kernel, *process, calling_tid);
            }
#endif
            auto retired = kernel.scheduler().exit_thread(pid, calling_tid);
            if (!retired)
            {
                runtime_failure = retired.status();
                started = false;
                complete = false;
                return error(retired.status());
            }
#ifdef OK_PRIVATE_POLL_MASK
            if (auto status = PrivateChildExit::thread_exited(
                    kernel.scheduler(),
                    pid,
                    calling_tid,
                    sched::ChildExitStatus::normal(static_cast<i32>(a[0])),
                    private_signal_find
                );
                !status)
            {
                runtime_failure = status;
                started = false;
                complete = false;
                return error(status);
            }
#endif
            if (retired.value() == 0)
            {
                finish(kernel, pid, static_cast<i32>(a[0]));
            }
        }
        else
        {
            finish(kernel, pid, static_cast<i32>(a[0]));
        }
        complete = false;
        return 0;
    }
    if (number == N::fork)
    {
        return fork_process(kernel, pid, process, calling_tid, complete);
    }
    if (number == N::execve)
    {
        return exec_image(kernel, pid, process, calling_tid, space, a, complete);
    }
    if (number == N::wait4)
    {
        constexpr uptr options = OK_WNOHANG | OK_WUNTRACED | OK_WCONTINUED;
        const auto selector = static_cast<i32>(a[0]);
        if ((a[2] & ~options) || a[3])
        {
            return -22;
        }
        if (selector == (-2147483647 - 1))
        {
            return -3;
        }
        ChildWaitRequest request{selector, a[1], (a[2] & OK_WNOHANG) != 0};
        if (selector == 0)
        {
            request.group = process->process_group_id();
        }
        else if (selector < -1)
        {
            request.group = static_cast<u32>(-static_cast<i64>(selector));
        }
        request.stopped = (a[2] & OK_WUNTRACED) != 0;
        request.continued = (a[2] & OK_WCONTINUED) != 0;
        request.raw_options = static_cast<u32>(a[2]);
        return begin_child_wait(kernel, pid, request, complete);
    }

    if (number == N::pipe || number == N::pipe2)
    {
        if (!uaccess::user_range(space, a[0], sizeof(i32) * 2, true))
        {
            return -14;
        }
        auto fds = kernel.posix().pipe(number == N::pipe2 ? static_cast<u32>(a[1]) : 0);
        if (!fds)
        {
            return error(fds.status());
        }
        if (!uaccess::copy_to_user(space, a[0], fds.value().data(), sizeof(i32) * 2))
        {
            static_cast<void>(kernel.posix().close(fds.value()[0]));
            static_cast<void>(kernel.posix().close(fds.value()[1]));
            return -14;
        }
        return 0;
    }
    if (number == N::readv || number == N::writev)
    {
        const auto fd = static_cast<i32>(a[0]);
        const auto pinned = kernel.posix().pin(fd);
        auto* description = pinned.get();
        const bool writing = number == N::writev;
        if (writing && description && description->writable
            && description->control.kind == fs::ControlNodeKind::cpu_online)
        {
            return cpu_control_writev(kernel, pid, description->control.index, a[1], a[2], complete);
        }
        if (a[2] > PipeVectors::call_limit)
        {
            return -22;
        }
        const usize given = a[2];
        PipeVectors request{.given = given > PipeVectors::capacity ? given : 0};
        usize total = 0;
        bool wide = false, outside = false;
        for (usize i = 0; i < given; i += PipeVectors::capacity)
        {
            std::array<PipeVector, PipeVectors::capacity> part{};
            const auto count = given - i < part.size() ? given - i : part.size();
            if (!uaccess::copy_from_user(space, part.data(), a[1] + i * sizeof(PipeVector), count * sizeof(PipeVector)))
            {
                return -14;
            }
            for (const auto& vector : std::span{part}.first(count))
            {
                wide = wide || vector.length > static_cast<usize>(__INTPTR_MAX__) - total;
                total += wide ? 0 : vector.length;
                outside = outside || !uaccess::user_bounds(vector.base, vector.length);
                request.take(vector);
            }
        }
        if (!description || !(writing ? description->writable : description->readable))
        {
            return -9;
        }
        // A malformed sum takes precedence over any payload address fault.
        if (wide)
        {
            return -22;
        }
        if (outside)
        {
            return -14;
        }
        if (request.given)
        {
            // A byte stream or a file may end short. A record may not.
            if (description->module_file || description->desktop || description->unix_datagram
                || (!writing && description->input_console)
                || !(
                    description->pty_endpoint || description->pipe != sched::invalid_description || description->node
                    || description->native_shared_file || (writing && description->console)
                ))
            {
                return -22;
            }
            request.count += !request.count; // Zero would denote a scalar request.
            total = *request.staged_count(static_cast<usize>(__INTPTR_MAX__));
        }
        const std::span<const PipeVector> vectors{request.entries.data(), request.count};
        if (description->pty_endpoint)
        {
            const auto staged = writing || total < sched::private_pty::RawPtyTable<>::queue_capacity
                                    ? total
                                    : sched::private_pty::RawPtyTable<>::queue_capacity;
            return begin_pty_io(
                kernel,
                *process,
                calling_tid,
                static_cast<i32>(a[0]),
                pinned.id(),
                a[1],
                staged,
                writing,
                complete,
                request
            );
        }
        if (description->desktop)
        {
            return desktop_vector_io(kernel, *process, static_cast<i32>(a[0]), vectors, writing, complete);
        }
        if (description->module_file)
        {
            return module_file_vector_io(kernel, *process, fd, vectors, writing, complete, *description, std::nullopt);
        }
        if (!total)
        {
            return 0;
        }
        if (writing && description->native_shared_file)
        {
            if (auto status = shared_files.check_write(description->native_shared_file, total); !status)
            {
                return error(status);
            }
        }
        if (description->pipe != sched::invalid_description)
        {
            return writing ? begin_pipe_write(
                                 kernel,
                                 *process,
                                 calling_tid,
                                 static_cast<i32>(a[0]),
                                 pinned.id(),
                                 a[1],
                                 total,
                                 complete,
                                 request
                             )
                           : begin_pipe_read(
                                 kernel,
                                 *process,
                                 calling_tid,
                                 static_cast<i32>(a[0]),
                                 pinned.id(),
                                 a[1],
                                 total,
                                 complete,
                                 request
                             );
        }
        // A console read checks its mappings after the job check.
        if (!writing && description->input_console)
        {
            return tty_console_read(kernel, *process, *caller, *description, vectors, complete, a, true);
        }
        if (writing && description->console)
        {
            return tty_console_write(
                kernel,
                *process,
                *caller,
                *description,
                vectors,
                static_cast<i32>(a[0]),
                complete
            );
        }
        return file_io::begin(
            kernel,
            *process,
            pinned,
            fd,
            {.writing = writing, .size = total, .vectors = request},
            complete
        );
    }
    if (number == N::rename || number == N::link || number == N::renameat || number == N::renameat2
        || number == N::linkat)
    {
        const bool relative = number == N::renameat || number == N::renameat2 || number == N::linkat;
        PathString source, destination;
        if (auto status = pathname_from_user(space, a[relative ? 1 : 0], source); !status.ok())
        {
            return error(status);
        }
        if (auto status = pathname_from_user(space, a[relative ? 3 : 1], destination); !status.ok())
        {
            return error(status);
        }
        Status result;
        if (number == N::rename)
        {
            result = kernel.posix().rename(source.view(), destination.view());
        }
        else if (number == N::link)
        {
            result = kernel.posix().link(source.view(), destination.view());
        }
        else if (number == N::renameat || number == N::renameat2)
        {
            result = kernel.posix().renameat(
                static_cast<i32>(a[0]),
                source.view(),
                static_cast<i32>(a[2]),
                destination.view(),
                number == N::renameat2 ? static_cast<u32>(a[4]) : 0
            );
        }
        else
        {
            result = kernel.posix().linkat(
                static_cast<i32>(a[0]),
                source.view(),
                static_cast<i32>(a[2]),
                destination.view(),
                static_cast<u32>(a[4])
            );
        }
        return result.ok() ? 0 : error(result);
    }
    if (number == N::symlink || number == N::symlinkat)
    {
        PathString target, path;
        if (auto status = pathname_from_user(space, a[0], target); !status.ok())
        {
            return error(status);
        }
        if (auto status = pathname_from_user(space, a[number == N::symlink ? 1 : 2], path); !status.ok())
        {
            return error(status);
        }
        return error(kernel.posix().symlinkat(
            target.view(),
            number == N::symlink ? posix::at_FDCWD : static_cast<i32>(a[1]),
            path.view()
        ));
    }
    if ((number == N::pread64 || number == N::pwrite64) && static_cast<__INTPTR_TYPE__>(a[3]) < 0)
    {
        return -22;
    }
    if ((number == N::truncate || number == N::ftruncate) && static_cast<__INTPTR_TYPE__>(a[1]) < 0)
    {
        return -22;
    }
    syscall::Request request{.number = number, .caller = pid};
    const bool positioned = number == N::pread64 || number == N::pwrite64;
    const bool transfer = number == N::read || number == N::write || positioned;
    const auto fd = static_cast<i32>(a[0]);
    const auto pinned = transfer || number == N::lseek ? kernel.posix().pin(fd) : sched::PinnedDescription{};
    auto* description = pinned.get();
    if (transfer && !description)
    {
        return -OK_EBADF;
    }
    // A CPU online attribute: the hotplug route, before every node path.
    if ((number == N::write || number == N::pwrite64) && description && description->writable
        && description->control.kind == fs::ControlNodeKind::cpu_online)
    {
        return cpu_control_write(kernel, pid, description->control.index, a[1], a[2], complete);
    }
    if (transfer && description && description->module_file)
    {
        return module_file_io(
            kernel,
            *process,
            a,
            number == N::write || number == N::pwrite64,
            complete,
            *description,
            number == N::pread64 || number == N::pwrite64
        );
    }
    // lseek on a module file: Linux's noop_llseek (DRM's), the position stays 0.
    if (number == N::lseek && description && description->module_file)
    {
        return a[2] <= 2 ? 0 : -22;
    }
    if (number == N::lseek && description && (description->node || description->native_shared_file))
    {
        return file_io::begin(
            kernel,
            *process,
            pinned,
            fd,
            {.kind = file_io::Kind::seek,
             .offset = static_cast<u64>(static_cast<__INTPTR_TYPE__>(a[1])),
             .limit = a[2] <= 2 ? a[2] : 0},
            complete
        );
    }
    if (number == N::read && description && description->node
        && description->node->display_node().kind != fs::DisplayNodeKind::none)
    {
        i64 result{};
        const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pinned);
        static_cast<void>(display_read(kernel, *process, a, complete, result));
        return result;
    }
    if ((number == N::read || number == N::write) && description && description->desktop)
    {
        i64 result{};
        static_cast<void>(desktop_io(kernel, *process, a, number == N::write, complete, result));
        return result;
    }
    if ((number == N::read || number == N::write) && description && description->pty_endpoint)
    {
        const bool writing = number == N::write;
        const auto count = writing || a[2] < sched::private_pty::RawPtyTable<>::queue_capacity
                               ? a[2]
                               : sched::private_pty::RawPtyTable<>::queue_capacity;
        return begin_pty_io(
            kernel,
            *process,
            calling_tid,
            static_cast<i32>(a[0]),
            pinned.id(),
            a[1],
            count,
            writing,
            complete
        );
    }
    if (number == N::write && description && description->writable && description->pipe != sched::invalid_description)
    {
        return begin_pipe_write(
            kernel,
            *process,
            calling_tid,
            static_cast<i32>(a[0]),
            pinned.id(),
            a[1],
            a[2],
            complete
        );
    }
    if (number == N::read && description && description->readable && description->pipe != sched::invalid_description)
    {
        return begin_pipe_read(
            kernel,
            *process,
            calling_tid,
            static_cast<i32>(a[0]),
            pinned.id(),
            a[1],
            a[2],
            complete
        );
    }
    if (number == N::write && description && description->console && description->writable)
    {
        const PipeVector vector{a[1], a[2]};
        return tty_console_write(
            kernel,
            *process,
            *caller,
            *description,
            {&vector, 1},
            static_cast<i32>(a[0]),
            complete
        );
    }
    if (number == N::read && description && description->input_console)
    {
        const PipeVector vector{a[1], a[2]};
        return tty_console_read(kernel, *process, *caller, *description, {&vector, 1}, complete, a, false);
    }
    for (usize i = 0; i < 6; ++i)
    {
        request.args[i] = a[i];
    }
    if (number == N::lseek)
    {
        request.args[1] = static_cast<u64>(static_cast<__INTPTR_TYPE__>(a[1]));
    }
    constexpr usize capacity = sched::pipe_capacity + 1;
    PathString path;
    int path_arg = -1, output_arg = -1, input_arg = -1;
    usize output_size = 0, input_size = 0;
    bool variable_output = false;
    switch (number)
    {
        case N::read:
        case N::pread64:
        case N::getdents:
        case N::getdents64:
            output_arg = 1;
            output_size = a[2] < sched::pipe_capacity ? a[2] : sched::pipe_capacity;
            request.args[2] = output_size;
            variable_output = true;
            break;
        case N::write:
        case N::pwrite64:
        {
            input_arg = 1;
            const usize limit = number == N::write && description && description->pipe != sched::invalid_description
                                    ? capacity
                                    : sched::pipe_capacity;
            input_size = a[2] < limit ? a[2] : limit;
            request.args[2] = input_size;
            break;
        }
        case N::truncate:
        case N::open:
        case N::creat:
        case N::mkdir:
        case N::unlink:
        case N::rmdir:
        case N::chdir:
        case N::access:
            path_arg = 0;
            break;
        case N::openat:
        case N::mkdirat:
        case N::unlinkat:
        case N::faccessat:
        case N::faccessat2:
            path_arg = 1;
            break;
        case N::stat:
        case N::lstat:
            path_arg = 0;
            output_arg = 1;
            output_size = sizeof(ok_stat);
            break;
        case N::fstat:
            output_arg = 1;
            output_size = sizeof(ok_stat);
            break;
        case N::newfstatat:
            path_arg = 1;
            output_arg = 2;
            output_size = sizeof(ok_stat);
            break;
        case N::fstat_v2:
            output_arg = 1;
            output_size = sizeof(ok_stat_v2);
            break;
        case N::newfstatat_v2:
            path_arg = 1;
            output_arg = 2;
            output_size = sizeof(ok_stat_v2);
            break;
        case N::readlink:
        case N::readlinkat:
        {
            const bool relative = number == N::readlinkat;
            path_arg = relative ? 1 : 0;
            output_arg = relative ? 2 : 1;
            const usize size_arg = relative ? 3 : 2;
            if (a[size_arg] == 0)
            {
                return -22;
            }
            output_size = a[size_arg] < path_capacity ? a[size_arg] : path_capacity - 1;
            request.args[size_arg] = output_size;
            variable_output = true;
            break;
        }
        case N::getcwd:
            output_arg = 0;
            output_size = a[1] < capacity ? a[1] : capacity;
            request.args[1] = output_size;
            break;
        case N::uname:
            output_arg = 0;
            output_size = sizeof(posix::UnameInfo);
            break;
        case N::getrlimit:
            output_arg = 1;
            output_size = sizeof(posix::ResourceLimit);
            break;
        case N::sysinfo:
            output_arg = 0;
            output_size = sizeof(posix::SystemInfo);
            break;
        case N::getrandom:
            output_arg = 0;
            output_size = a[1] < capacity ? a[1] : capacity;
            request.args[1] = output_size;
            variable_output = true;
            break;
        case N::kill:
#ifdef OK_PRIVATE_POLL_MASK
            return native_process_kill(kernel, *process, a[0], a[1]);
#else
            return -95;
#endif
        case N::fsync:
        case N::fdatasync:
        case N::ftruncate:
        case N::close:
        case N::close_range:
        case N::dup:
        case N::dup2:
        case N::dup3:
        case N::lseek:
        case N::getpid:
        case N::getppid:
        case N::setpgid:
        case N::getpgid:
        case N::getpgrp:
        case N::getsid:
        case N::setsid:
        case N::gettid:
        case N::getuid:
        case N::getgid:
        case N::geteuid:
        case N::getegid:
        case N::umask:
        case N::fcntl:
        case N::fchdir:
        case N::sched_yield:
            break;
        default:
            return -38;
    }
    // Reads and writes of node-backed and shared memory files and every fsync
    // run the bodies the free path shares (ok/user/linux_file_io.hpp); the
    // builtin table handlers of these numbers call the same PosixService
    // operations.
    if ((transfer && description && (description->node || description->native_shared_file) && !description->console
         && !description->input_console && !description->pty_endpoint
         && description->pipe == sched::invalid_description)
        || number == N::fsync || number == N::fdatasync)
    {
        const bool writing = number == N::write || number == N::pwrite64;
        if (writing && description->writable && description->native_shared_file)
        {
            if (auto status = shared_files.check_write(description->native_shared_file, a[2]); !status)
            {
                return error(status);
            }
        }
        if (number == N::fsync || number == N::fdatasync)
        {
            return file_io::sync(kernel, *process, fd, false, complete);
        }
        return file_io::begin(
            kernel,
            *process,
            pinned,
            fd,
            {positioned ? file_io::Kind::positioned : file_io::Kind::sequential,
             writing,
             a[1],
             a[2],
             a[3],
             static_cast<u64>(__INTPTR_MAX__)},
            complete
        );
    }
    if (path_arg >= 0)
    {
        if (auto status = pathname_from_user(space, a[path_arg], path); !status.ok())
        {
            return error(status);
        }
        request.args[path_arg] = reinterpret_cast<uptr>(path.c_str());
    }
    if (number == N::ftruncate)
    {
        return file_io::FileCalls::ftruncate(kernel, *process, fd, a[1], complete);
    }
    if (number == N::truncate)
    {
        return file_io::FileCalls::truncate(kernel, *process, path.view(), a[1], complete);
    }
    if (number == N::open || number == N::openat || number == N::creat)
    {
        const bool relative = number == N::openat;
        const bool create = number == N::creat;
        const auto flags =
            create ? posix::o_CREAT | posix::o_WRONLY | posix::o_TRUNC : static_cast<u32>(a[relative ? 2 : 1]);
        if (flags & posix::o_TRUNC)
        {
            const auto mode = relative ? a[3] : (create ? a[1] : a[2]);
            return file_io::FileCalls::open(
                kernel,
                *process,
                relative ? fd : posix::at_FDCWD,
                path.view(),
                flags,
                static_cast<u32>(mode),
                ~u64{0},
                complete
            );
        }
    }
    alignas(16) std::array<std::byte, 256> small;
    std::span<std::byte> buffer{small};
    TransferLease lease;
    if (input_size > small.size() || output_size > small.size())
    {
        buffer = lease.acquire();
        if (buffer.empty())
        {
            return -12;
        }
    }
    if (input_arg >= 0)
    {
        if (!uaccess::copy_from_user(space, buffer.data(), a[input_arg], input_size))
        {
            return -14;
        }
        request.args[input_arg] = reinterpret_cast<uptr>(buffer.data());
    }
    if (output_arg >= 0)
    {
        // Path queries copy only the returned bytes. Unused capacity can
        // extend beyond the caller's mapped buffer.
        if (number != N::readlink && number != N::readlinkat && number != N::getcwd
            && !uaccess::user_range(space, a[output_arg], output_size, true))
        {
            return -14;
        }
        // Clear only the admitted output, including any ABI padding.
        if (output_size > buffer.size())
        {
            return -14;
        }
        for (usize i = 0; i < output_size; ++i)
        {
            OK_PATH_COUNT(output_bytes);
            buffer[i] = std::byte{};
        }
        request.args[output_arg] = reinterpret_cast<uptr>(buffer.data());
    }
    // A free call takes only a builtin direct handler; any other number runs
    // again under the kernel lock (nothing above changed state for it).
    syscall::Response result{};
    if (free)
    {
        const auto handled = kernel.syscalls().dispatch_free(request);
        if (!handled)
        {
            if (smp::request_locked_retry())
            {
                return 0;
            }
            result = kernel.syscalls().dispatch(request);
        }
        else
        {
            result = *handled;
        }
    }
    else
    {
        result = kernel.syscalls().dispatch(request);
    }
    if (!result.status.ok())
    {
        if (result.status.code() == StatusCode::would_block && blocked_caller())
        {
            complete = false;
        }
        return error(result.status);
    }
    if (output_arg >= 0)
    {
        if (number == N::getcwd)
        {
            output_size = static_cast<usize>(result.value) + 1;
        }
        if (variable_output)
        {
            if (result.value < 0 || static_cast<u64>(result.value) > output_size)
            {
                return -14;
            }
            output_size = static_cast<usize>(result.value);
        }
        if (!uaccess::copy_to_user(space, a[output_arg], buffer.data(), output_size))
        {
            return -14;
        }
    }
    // A file or device read fills the request one buffer at a time, as on
    // Linux, until a chunk comes back short. Pipes, PTYs and the console
    // returned above with their own semantics.
    if (number == N::read && description && description->node && output_size == sched::pipe_capacity)
    {
        usize total = output_size;
        while (total < a[2])
        {
            const usize wanted = a[2] - total < sched::pipe_capacity ? a[2] - total : sched::pipe_capacity;
            request.args[1] = reinterpret_cast<uptr>(buffer.data());
            request.args[2] = wanted;
            const auto more = free ? kernel.syscalls().dispatch_free(request).value_or(syscall::Response{.value = -1})
                                   : kernel.syscalls().dispatch(request);
            if (!more.status.ok() || more.value <= 0)
            {
                break;
            }
            const auto chunk = static_cast<usize>(more.value);
            if (chunk > wanted || !uaccess::copy_to_user(space, a[1] + total, buffer.data(), chunk))
            {
                break;
            }
            total += chunk;
            if (chunk < wanted)
            {
                break;
            }
        }
        return static_cast<i64>(total);
    }
    return result.value;
}
} // namespace
} // namespace runtime_detail
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_PRIVATE_FUTEX_PEER_FIXTURE)
#include "../../../tests/native/private_futex_peer_fixture.hpp"
#endif
namespace
{
Status start_boot_services(Kernel& kernel)
{
    // Allocation becomes possible only after supervisor mappings are established.
    if (auto status = activate_pool(&kernel); !status)
    {
        return status;
    }
    kernel.scheduler().bind_pipe_pages(page_pool);
    if (auto status = shared_files.bind(page_pool); !status)
    {
        return status;
    }
    if (auto status = kernel.scheduler().set_shared_memory_files(shared_files); !status)
    {
        return status;
    }
    auto shm = shared_files.storage();
    shm.resize = resize_shm;
    if (auto status = kernel.vfs().mount_shm(shm); !status)
    {
        return status;
    }
    if (!kernel.vfs().shm_mounted())
    {
        emit("OK_SHM skipped: selected filesystem has no /dev/shm mount point\n");
    }
    if (ok_boot_entropy != nullptr)
    {
        if (auto status = ok_boot_entropy(kernel.posix()); !status.ok())
        {
            return status;
        }
    }
    return {};
}
} // namespace

Status start(Kernel& kernel, fs::BootArchive archive)
{
#ifdef OK_KERNEL_FREESTANDING
    // Root selection and native services run on the original boot stack.
    // Bounds are a current-SP check, not faulting guards or a usage budget.
    if (auto status = require_cpu_service_stack(); !status)
    {
        return status;
    }
#endif
    if (shutdown_admission_closed || native_shutdown_pending())
    {
        return Status::busy("native shutdown has closed runtime admission");
    }
    if (started || original_shutdown_owner.runtime)
    {
        return Status::already_exists("native runtime already bound its original init");
    }
    if (!runtime_failure)
    {
        return runtime_failure;
    }
    if (auto status = linux_udp_receive_start_status(); !status)
    {
        return status;
    }
    if (!hw::supported())
    {
        return Status::unsupported("native execution backend is unavailable");
    }
    if (!archive.data || !archive.initial_program)
    {
        return Status::invalid_argument("missing boot archive");
    }
    // Device interrupts arrive through the backend's trap vectors, so the
    // backend and the interrupt service start before the root is mounted:
    // the root's disk and the entropy source then complete through their
    // lines instead of being polled.
    if (auto status = hw::initialize(); !status.ok())
    {
        return status;
    }
    // A controller that cannot start leaves the devices polled.
    if (auto status = interrupt::start_platform_irqs(); !status.ok())
    {
        emit("OK_IRQ_FAIL ");
        emit(status.message());
        emit("\n");
    }
    if (auto status = fs::mount_archive(kernel.vfs(), {archive.data, archive.size}); !status.ok())
    {
        return status;
    }
    // The distribution's root provider may cache file pages in kernel frames.
    fs::set_storage_page_memory(&kernel.memory());
    kernel_procfs.attach(kernel_proc_source(kernel));
#if defined(OK_LIBLINUX_NET)
    // Before the distribution's own drivers look for a card, and before a disk covers the archive.
    domain::load_boot_drivers(kernel);
#endif
    if (ok_boot_filesystem != nullptr)
    {
        if (auto status = ok_boot_filesystem(kernel.vfs()); !status.ok())
        {
            return status;
        }
    }
    if (auto status = start_boot_services(kernel); !status)
    {
        return status;
    }
    // The distribution preloads optional drivers while selecting the root.
    if (auto playback = audio::start_service(); !playback)
    {
        emit("OK_AUDIO unavailable\n");
    }
    // Root selection can cover the directory retained by early diagnostics.
    // Kernel GUI/services must start in the selected root as well as /init.
    if (auto status = kernel.posix().activate(0); !status.ok())
    {
        return status;
    }
    if (auto status = kernel.posix().chdir("/"); !status.ok())
    {
        return status;
    }
    if (auto status = start_stacks(kernel); !status)
    {
        return status;
    }
    shared_capture.set_entry(enter_unlocked);
    emit_pool_stats();
    network_kernel = &kernel;
    emit_entry_stack_stats();
#ifdef OK_ENABLE_TEST_POINTS
    if (auto status = check_runtime_objects(); !status)
    {
        return status;
    }
    if (auto status = check_mapped_dirty_queue(); !status)
    {
        return status;
    }
    if (auto status = check_module_user_mappings(kernel); !status)
    {
        return status;
    }
    if (auto status = check_module_call_signals(kernel); !status)
    {
        return status;
    }
    emit_pool_stats();
#endif
    if (auto status = arch::initialize_clock(); !status.ok())
    {
        return status;
    }
    // CPU time (docs/modules/procfs.md) counts from here on.
#ifdef OK_KERNEL_FREESTANDING
    kernel.scheduler().set_accounting_clock(arch::accounting_nanoseconds);
#else
    kernel.scheduler().set_accounting_clock(
        []() noexcept -> u64
        {
            const auto now = arch::monotonic_nanoseconds();
            return now ? now.value() : 0;
        }
    );
#endif
    // A missing RTC does not prevent boot. The first anchor attempt is terminal
    // for this boot, and fork/exec never repeat it or substitute monotonic time.
    const auto realtime_status = arch::initialize_realtime();
#ifdef OK_KERNEL_FREESTANDING
    if (auto status = start_clock_pages(); !status)
    {
        return status;
    }
#endif
    kernel.vfs().set_ram_clock(
        [](fs::EpochTimestamp& now)
        {
            const auto time = arch::realtime();
            if (!time)
            {
                return false;
            }
            now.seconds = time.value().seconds;
            now.nanoseconds = time.value().nanoseconds;
            return true;
        }
    );
    const auto realtime_info = arch::realtime_info();
    emit("OK_REALTIME scope=runtime state=");
    emit_number(static_cast<u32>(realtime_info.state));
    emit(" source=");
    emit_number(static_cast<u32>(realtime_info.source));
    emit(" source_resolution_ns=");
    emit_number(realtime_info.source_resolution_ns);
    emit(" acquisition_span_ns=");
    emit_number(realtime_info.acquisition_span_ns);
    emit(" accuracy=unknown available=");
    emit_number(realtime_status ? 1 : 0);
    if (const auto now = arch::realtime(); realtime_status && now)
    {
        emit(" epoch_seconds=");
        emit_number(static_cast<u64>(now.value().seconds));
    }
    emit("\n");
    auto pid = install_init(kernel, archive);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = kernel.scheduler().find(pid.value());
    static_cast<void>(kernel.scheduler().set_runnable(pid.value()));
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_PRIVATE_FUTEX_PEER_FIXTURE)
    if (auto status = setup_peer_fixture(kernel, pid.value()); !status)
    {
        return status;
    }
#endif
    started = true;
    runtime_kernel = &kernel;
    // The kernel and preemption ticks leave native threads to the step.
    kernel.scheduler().set_native_userland(true);
    // This static singleton has one boot lifetime and no reconstruction/reset API.
    original_shutdown_owner = {&original_shutdown_owner, 1, pid.value(), process->leader().tid};
    emit("OK_NATIVE scope=hardware init=loaded\n");
    arm_kernel_checks();
    // A free syscall that waits for a filesystem gate or polls a device
    // serves its CPU's lines: a kernel-lock holder may wait for one routed
    // here.
    if constexpr (!dispatch_policy::bkl_dispatch_forced)
    {
        smp::spin_service = interrupt::serve_local_interrupts;
    }
    // Every kernel lock acquisition made for a thread asks whether a group
    // transition froze its group (spec 4.8).
    smp::bkl_frozen_check = group_frozen;
    // A thread's lease-indexed records are its own CPU's (spec 4.14).
    smp::runs_thread = [](u64 owner, u64 tid) noexcept
    {
        const auto cpu = smp::current_cpu();
        if (runtime_kernel == nullptr || cpu >= runtime_kernel->scheduler().cpu_count())
        {
            return false;
        }
        const auto& slot = runtime_kernel->scheduler().cpu_slot(cpu);
        return slot.occupied() && slot.pid == owner && slot.tid == tid;
    };
    secondary_admission.store(true, std::memory_order_release);
    // A secondary may already be halted without a local tick.
    for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
    {
        smp::return_work[cpu].post();
    }
    return Status::success();
}

namespace
{
// A picked thread whose wait a signal interrupts, or whose readiness wake
// lost its data to a peer, completes that wait before it runs: the runtime's
// per-wait signal completions in order. `stay`: the thread does not run now.
enum class InterruptedWait : u8
{
    proceed,
    stay,
    failed,
};

InterruptedWait resume_interrupted_wait(
    Kernel& kernel,
    [[maybe_unused]] sched::ThreadRef chosen,
    [[maybe_unused]] u64 now,
    bool probed
)
{
#ifdef OK_PRIVATE_POLL_MASK
    const auto& current = kernel.scheduler().cpu_slot(smp::current_cpu());
    if (current.thread && (probed || current.thread->syscall_pending))
    {
        const auto* wait = signal_waits.find(*current.thread);
        const bool timed = wait && wait->timeout.armed();
        if (auto status = private_timer_service_wait(kernel, *current.process, timed, now); !status)
        {
            fail_runtime(status);
            return InterruptedWait::failed;
        }
        // An expiry decided the exit after this pick's delivery point: the
        // wait stays, and the next pick applies the exit.
        if (kernel.scheduler().pending_exit(chosen.pid))
        {
            return InterruptedWait::stay;
        }
    }
#endif
    std::optional<u64> reviewed;
    if (probed)
    {
        const auto cpu = smp::current_cpu();
#ifdef OK_PRIVATE_POLL_MASK
        // A disposition may have changed since housekeeping. Keep the probe across a stop.
        if (private_jobctl_stop_wait(kernel, *current.process, *current.thread))
        {
            return InterruptedWait::stay;
        }
#endif
        auto& scheduler = kernel.scheduler();
        scheduler.begin_probe(cpu);
        const auto& owner = scheduler.cpu_slot(cpu);
        auto& thread = *owner.thread;
        if (thread.wait_reason == sched::ThreadWaitReason::futex)
        {
            review_futex_clock(kernel, thread, now);
        }
        if (thread.native_deadline.armed() && thread.syscall_pending
            && owner.process->resources().personality == Personality::linux)
        {
            const auto clock = linux_bootstrap::review_clock(thread.native_frame);
            if (clock != 1)
            {
                const auto wait = scheduler.wait_snapshot(*owner.process, thread);
                reviewed = linux_bootstrap::sleep_sample(scheduler, chosen.pid, clock);
                const auto deadline = thread.native_deadline.deadline();
                if (!reviewed)
                {
                    if (scheduler.complete_wait(wait.ticket, sched::WaitCompletion::cancelled))
                    {
                        thread.native_deadline.cancel();
                        thread.syscall_pending = false;
                        if (auto status = set_result(*owner.process, thread.native_frame, clock == 11 ? -5 : -22);
                            !status)
                        {
                            fail_runtime(status);
                            return InterruptedWait::failed;
                        }
                    }
                }
                else if (*reviewed >= deadline)
                {
                    static_cast<void>(
                        scheduler.complete_wait(wait.ticket, sched::WaitCompletion::timeout, sched::WakeSource::timer)
                    );
                }
                else
                {
                    static_cast<void>(scheduler.arm_wait_deadline(
                        wait.ticket,
                        linux_bootstrap::clock_review(now, deadline - *reviewed),
                        sched::DeadlineAction::probe
                    ));
                }
            }
        }
    }
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
    auto* selected = kernel.scheduler().find_thread(chosen.pid, chosen.tid);
    if (!selected)
    {
        return InterruptedWait::proceed;
    }
    auto* owner = kernel.scheduler().find(chosen.pid);
    if (!owner)
    {
        return InterruptedWait::failed;
    }
    // Also inspect runnable continuations whose readiness wake lost its
    // data to a peer. A wake alone has not completed the original read.
    if (linux_udp_receive_object(*selected).pool)
    {
        if (private_linux_udp_signal_ready(kernel, *owner, *selected)
            && !private_linux_udp_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (
        const auto* wait = signal_waits.find(*selected); wait && wait->phase == PrivateSignalWaitState::Phase::waiting
    )
    {
        if (!private_signal_wait_complete(kernel, *owner, *selected, now))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_pipe_signal_ready(kernel, *owner, *selected))
    {
        if (!private_pipe_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_pipe_write_signal_ready(kernel, *owner, *selected))
    {
        if (!private_pipe_write_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_child_signal_ready(kernel, *owner, *selected))
    {
        if (!private_child_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_futex_signal_ready(kernel, *owner, *selected))
    {
        if (!private_futex_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_poll_signal_ready(kernel, *owner, *selected))
    {
        if (!private_poll_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (private_terminal_signal_ready(kernel, *owner, *selected))
    {
        if (!private_terminal_signal_complete(kernel, *owner, *selected))
        {
            return InterruptedWait::stay;
        }
    }
    else if (
        kernel.scheduler().wait_snapshot(*owner, *selected).state == sched::ProcessState::blocked
        && !private_sleep_signal_complete(kernel, *owner, *selected, reviewed)
    )
    {
        return InterruptedWait::stay;
    }
#endif
    return InterruptedWait::proceed;
}
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
#define OK_STEP_SIGNALS 1
#endif
// Signal generation probes the waits a pending signal may interrupt (spec
// 4.7), and each owner checks again when it parks. The audit (spec 4.10)
// looks for a parked, unprobed thread whose wait a pending signal would
// interrupt: a missed probe, repaired (probed and queued) and counted in
// audit_repairs. Returns the repairs.
usize audit_signal_probes([[maybe_unused]] Kernel& kernel)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    usize repairs = 0;
#if defined(OK_STEP_SIGNALS)
    for (auto& candidate : kernel.scheduler().processes())
    {
        if (candidate.created() || candidate.departed() || candidate.job_control().stopped)
        {
            continue;
        }
        for (auto& thread : candidate.live_threads())
        {
            const auto wait = kernel.scheduler().wait_snapshot(candidate, thread);
            if (!thread.native_active || wait.view != sched::SchedulerState::WaitView::parked
                || wait.wait_class == sched::WaitClass::deferred || wait.probed)
            {
                continue;
            }
            // A pipe owner may resume on another CPU during the audit.
            const bool pipe =
                wait.reason == sched::ThreadWaitReason::pipe_read || wait.reason == sched::ThreadWaitReason::pipe_write;
            u32 signal{};
            sched::SignalAction action{};
            const bool ready = pipe ? wait.wait_class == sched::WaitClass::interruptible
                                          && private_signal_interrupting(kernel, candidate, thread, signal, action)
                                    : private_wait_signal_ready(kernel, candidate, thread, wait, 0);
            if (ready && kernel.scheduler().probe_wait(wait.ticket))
            {
                smp::count_check(smp::KernelCheck::audit_repairs, "audit: interrupted wait without a probe");
                ++repairs;
            }
        }
    }
#endif
    return repairs;
}

// CPU 0 audits the queue state every 256th housekeeping pass (spec 4.10);
// only the housekeeping token's holder touches the countdowns.
constinit u32 audit_countdown{};
constinit u32 poll_audit_countdown{};

// Job snapshots seal under task_table. Deliver outside it under the signal
// gate, with a fixed budget even when every member is parked.
void service_job_signals(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    for (usize sent = 0; sent < sched::job_signal_budget && scheduler.job_work_pending(); ++sent)
    {
        const auto next = scheduler.take_job_signal();
        if (!next)
        {
            break;
        }
        if (next->signal == OK_SIGKILL)
        {
            // No signal queue, allocation or disposition can refuse a kill.
#ifdef OK_PRIVATE_POLL_MASK
            if (auto* state = private_signal_find(next->pid))
            {
                state->group_kill = true;
            }
#endif
            request_group_exit(kernel, next->pid, {0, OK_SIGKILL});
        }
#ifdef OK_PRIVATE_POLL_MASK
        else if (auto* recipient = scheduler.find(next->pid))
        {
            static_cast<void>(generate_native_process_signal(
                kernel,
                *recipient,
                next->signal,
                next->sender_pid,
                next->sender_uid,
                true
            ));
        }
#endif
    }
}

bool service_deadlines(Kernel& kernel)
{
    // Due deadlines (spec 4.6): thread keys time out, retry or probe their
    // wait here; due process keys run their timers below. Poll timeouts,
    // sleeps and PTY VTIME timers are thread keys, so no step scans them.
    std::array<u16, sched::max_processes> due_timers;
    usize due_timer_count = 0;
    // Publish seat readiness at the expiry sample before completing polls.
    const auto expiry =
        expire_at_sample(kernel.scheduler(), [&] { return display_service(kernel); }, due_timers, due_timer_count);
    if (!expiry)
    {
        fail_runtime(expiry.status());
        return false;
    }
    const auto now = expiry.value();
    kernel.scheduler().sample_load(now);
    kernel.posix().set_monotonic_time(now, arch::clock_resolution_ns());
#if defined(OK_STEP_SIGNALS)
    // A picked waiter also checks its own timer key if this pass leaves a backlog.
    private_timer_service_due(kernel, now, {due_timers.data(), due_timer_count});
#endif
    return true;
}

// Housekeeping (spec 4.10): pending process work and the global
// wait tables, run by one CPU at a time (the try-only housekeeping token)
// under the kernel lock, which their tables still need. CPU 0 runs them on
// every pass. A secondary only tries for due deadlines or job work.
bool housekeeping(Kernel& kernel, StepLock& lock, smp::CpuId cpu, u64 now)
{
    auto& scheduler = kernel.scheduler();
    if (!lock.held() && !display_service_due() && scheduler.earliest_deadline() <= now)
    {
        // Expire thread tickets even while another CPU holds the BKL.
        const SignalHold signals;
        scheduler.expire_wait_deadlines(now);
    }
    if (cpu && scheduler.earliest_deadline() > now && !scheduler.job_work_pending())
    {
        return true;
    }
    const HousekeepingTurn turn{lock, cpu == 0};
    if (!turn)
    {
        return true;
    }
#ifdef OK_MEMORY_PRESSURE
    if (!cpu)
    {
        service_pressure(kernel, now);
    }
#endif
    // Timers, the tty outbox, owed signals, settle, reap and the signal audit
    // read or write signal state (WP7b).
    const SignalHold signals;
    service_job_signals(kernel);
    // Retained owner/pin cleanup, only while something is retained.
    if (auto retired = retry_quarantined_retirement(); !retired)
    {
        runtime_failure = retired;
    }
    if (shared_files.retirement_pending())
    {
        if (auto retired = shared_files.retry_retirement(); !retired)
        {
            runtime_failure = retired;
        }
    }
    if (!runtime_failure)
    {
        started = false;
        return false;
    }
    // CPU 0 reports threads whose affinity broke since its last pass.
    report_affinity_broken(kernel);
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_PRIVATE_FUTEX_PEER_FIXTURE)
    if (auto status = checkpoint_peer_fixture(kernel); !status)
    {
        fail_runtime(status);
        return false;
    }
    if (!started)
    {
        return false;
    }
#endif
    // The token's holder publishes the clock, a monotonic maximum.
    kernel.posix().set_monotonic_time(now, arch::clock_resolution_ns());
    using Scheduler = sched::SchedulerState;
    const auto changes = scheduler.take_wait_reviews();
    const bool departed = changes & Scheduler::review_owners;
    if (departed)
    {
#ifdef OK_SERVICE_POINT
        OK_SERVICE_POINT(owners);
#endif
        prune_pipe_waits(kernel);
        if (auto status = prune_departed_linux_udp_receives(kernel); !status)
        {
            fail_runtime(status);
            return false;
        }
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (!private_child_reap(kernel))
    {
        return false;
    }
#else
    static_cast<void>(kernel.scheduler().reap_orphans());
#endif
    if (!runtime_failure)
    {
        started = false;
        return false;
    }
    if (auto status = service_udp_receives(kernel, departed || (changes & Scheduler::review_udp)); !status)
    {
        fail_runtime(status);
        return false;
    }
    if (departed)
    {
        prune_pty_waits(kernel);
        prune_child_waits(kernel);
    }
    if (departed || (changes & Scheduler::review_tcp))
    {
#ifdef OK_SERVICE_POINT
        OK_SERVICE_POINT(polls);
#endif
        prune_poll_waits(kernel);
    }
    if (!runtime_failure)
    {
        started = false;
        return false;
    }
    if (!service_deadlines(kernel))
    {
        return false;
    }
#if defined(OK_STEP_SIGNALS)
    // Terminal signals queued by scheduler paths, then kernel signals owed to
    // waits that could not take them, retry here.
    tty_drain_outbox(kernel);
    private_jobctl_service(kernel);
    // A fatal decision either service made set a pending exit (spec 4.8):
    // the group's next picked thread applies it before anything else.
    if (!runtime_failure)
    {
        started = false;
        return false;
    }
#endif
#ifdef OK_PRIVATE_POLL_MASK
    // A stop never interrupts a wait; settle the ones only parked threads can take.
    private_jobctl_settle(kernel);
#endif
    if (!runtime_failure || !started)
    {
        started = false;
        return false;
    }
    if (cpu == 0 && ++audit_countdown == 256)
    {
        audit_countdown = 0;
        smp::detail::owner_add(smp::evidence_cpus[0].audit_passes);
        static_cast<void>(kernel.scheduler().audit_queues());
        static_cast<void>(audit_signal_probes(kernel));
        // Every 4th audit probes the parked polls (spec 4.10): a ready one
        // that no wake completed is a missing wake site (poll_audit_ready).
        if (++poll_audit_countdown == 4)
        {
            poll_audit_countdown = 0;
            static_cast<void>(kernel.scheduler().probe_poll_waiters());
        }
    }
    if (!runtime_failure || !started)
    {
        started = false;
        return false;
    }
    return true;
}

// The owner check at park (spec 4.7): a thread that leaves its CPU blocked
// records whether a signal can interrupt its wait (its interruptible class,
// read from its own wait objects while it still owns them), and is probed
// when a pending signal already interrupts it; put_prev then queues it. A
// pipe, futex or sleep waiter can classify its own records without the BKL.
void settle_park([[maybe_unused]] Kernel& kernel, [[maybe_unused]] StepLock& lock, [[maybe_unused]] smp::CpuId cpu)
{
#if defined(OK_STEP_SIGNALS)
    const auto& slot = kernel.scheduler().cpu_slot(cpu);
    if (!slot.occupied() || !slot.process || !slot.thread)
    {
        return;
    }
    auto& process = *slot.process;
    auto& thread = *slot.thread;
    const auto wait = kernel.scheduler().wait_snapshot(process, thread);
    if (!thread.native_active || wait.view == sched::SchedulerState::WaitView::not_waiting)
    {
        return;
    }
    if (private_signal_maybe_pending(kernel, process, thread))
    {
        const SignalHold signals;
        settle_slots.set(process.process_slot(), true);
    }
    if (wait.wait_class == sched::WaitClass::deferred)
    {
        // A sender may have selected this thread just before it armed.
        const SignalHold signals;
        private_park_condemn(kernel, process, thread);
        return;
    }
    if (!lock.held())
    {
        if (const auto call = pipe_continuation(thread); call.object.pool)
        {
            if (!private_pipe_wait_admitted(kernel, process, thread, call.writing))
            {
                const SignalHold signals;
                kernel.scheduler().settle_park(cpu, sched::WaitClass::none, false);
                private_park_condemn(kernel, process, thread);
                return;
            }
            bool pending = false;
            if (private_signal_maybe_pending(kernel, process, thread))
            {
                const SignalHold signals;
                u32 signal{};
                sched::SignalAction action{};
                pending = private_signal_interrupting(kernel, process, thread, signal, action);
            }
            kernel.scheduler().settle_park(cpu, sched::WaitClass::interruptible, pending);
            return;
        }
        if (const auto admitted = private_free_wait_admitted(kernel, process, thread, wait))
        {
            if (!*admitted)
            {
                const SignalHold signals;
                kernel.scheduler().settle_park(cpu, sched::WaitClass::none, false);
                private_park_condemn(kernel, process, thread);
                return;
            }
            if (!private_signal_maybe_pending(kernel, process, thread))
            {
                kernel.scheduler().settle_park(cpu, sched::WaitClass::interruptible, false);
                return;
            }
        }
    }
    lock.take();
    const SignalHold signals;
    const bool interruptible = private_signal_admit_blocked(kernel, process, thread, wait);
    const bool pending = interruptible && private_wait_signal_ready(kernel, process, thread, wait, 0);
    kernel.scheduler()
        .settle_park(cpu, interruptible ? sched::WaitClass::interruptible : sched::WaitClass::none, pending);
    if (!interruptible)
    {
        private_park_condemn(kernel, process, thread);
    }
#endif
}

// UNIX socket, file lock and inotify waits share the module restart origin.
// With a restart origin a signal ends it with EINTR or restarts it
// under SA_RESTART as it does a module's file call. Without an origin the wait
// stays uninterruptible; a kill ends it.
void bind_descriptor_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool device_only = false
)
{
    const auto wait = kernel.scheduler().wait_snapshot(process, thread);
    const auto& file = file_io::requests[process.thread_index(thread)];
    const bool stream_wait =
        file.caller.tid && file.stream_wait != sched::ThreadWaitReason::none && file.ticket == wait.ticket;
    const bool packet_wait =
        !pipe_continuation(thread).object.pool && !file.caller.tid
        && (wait.reason == sched::ThreadWaitReason::pipe_write || wait.reason == sched::ThreadWaitReason::pipe_read);
    const auto tag = wait.key >> 56;
    const bool descriptor_wait =
        wait.reason == sched::ThreadWaitReason::device_read
        && (ipc::sysv::wait_key(wait.key) || tag == 0x46 || tag == 0x49 || tag == (sched::mqueue_block_key >> 56)
            || tag == (sched::inotify_wait_key({}) >> 56));
    if (process.resources().personality != Personality::linux
        || (!wait.active && wait.completion != sched::WaitCompletion::ready)
        || wait.wait_class == sched::WaitClass::deferred
        || (device_only && !stream_wait && !packet_wait && wait.reason != sched::ThreadWaitReason::device_read)
        || (!descriptor_wait && !stream_wait && !packet_wait
            && linux_unix_path_call<lu::configured_native_profile()>(thread.native_frame, kernel.scheduler(), process)
                   == lu::UnixPathCall::none))
    {
        return;
    }
    // A sibling's mmap moves the captured origin holding mm.
    const sched::AddressSpaceGate::Hold space(process.resources().vm().mm);
    const auto origin = syscall_origins.identity(process, thread);
    const auto call = lu::NativeBridge<lu::configured_native_profile()>::decode_call(thread.native_frame, 1);
    if (!origin.capture || !call)
    {
        return;
    }
    // The binding of an earlier wait of this call, on another channel perhaps.
    syscall_origins.release_terminal(origin, thread.native_frame, false);
    static_cast<void>(syscall_origins.bind_module_call(
        origin,
        thread.native_frame,
        {wait.ticket, static_cast<i32>(static_cast<u32>(call.value().arguments[0])), wait.key, wait.reason}
    ));
}

// A newly trapped syscall's family and whether it runs without the kernel lock.
using Classified = lu::ClassifiedCall<lu::configured_native_profile()>;

struct SyscallRoute
{
    smp::KernelFamily family{smp::KernelFamily::other};
    bool free{};
    bool bail_out{};
    bool clock64{};
    bool socket_published{};
    std::optional<smp::FreeSyscall> named{};
    i32 fd{-1};
    std::optional<sched::PinnedDescription> pinned{};
    PipeContinuation continuation{};
};

// The owner reads only its lease. Hosted callers can lack an entry stack.
bool owns_udp_state(const sched::ThreadControlBlock& thread)
{
    const auto lease = thread.entry_stack;
    if (!lease.pool)
    {
        return native_udp_receive_object(thread.owner, thread.tid).pool
               || linux_udp_receive_object(thread.owner, thread.tid).pool;
    }
    if (lease.slot >= native_udp_receive_waits.size())
    {
        return false;
    }
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
    // A set bit vetoes the shortcut. Only the gated path reads the record.
    return linux_udp_receive_waits.published(lease.slot) || native_udp_receive_waits.published(lease.slot);
#else
    const net::ServiceScope service;
    const auto& linux_wait = linux_udp_receive_waits[lease.slot];
    const auto& native_wait = native_udp_receive_waits[lease.slot];
    return (linux_wait.pid == thread.owner && linux_wait.tid == thread.tid)
           || (native_wait.pid == thread.owner && native_wait.tid == thread.tid);
#endif
}

// A fresh trap must not displace an existing continuation.
bool owns_call_state(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    const auto pid = process.pid();
    const auto tid = thread.tid;
    if (thread.entry_stack.pool)
    {
        const auto owns = [&](const auto& table)
        {
            if (thread.entry_stack.slot >= table.size())
            {
                return false;
            }
            const auto& entry = table[thread.entry_stack.slot];
            return entry.pid == pid && entry.tid == tid && entry.object.pool;
        };
        return thread.console_wait_epoch || pipe_continuation(thread).object.pool || owns(pty_waits) || owns(poll_waits)
               || owns(child_waits) || owns_udp_state(thread) || vfs_continuations.pending(thread);
    }
    return thread.console_wait_epoch || pipe_continuation(thread).object.pool || pty_wait_object(pid, tid).pool
           || poll_object(pid, tid).pool || child_wait_object(pid, tid).pool || native_udp_receive_object(pid, tid).pool
           || linux_udp_receive_object(pid, tid).pool
           || vfs_continuations.pending(pid, tid) != decltype(vfs_continuations.pending(pid, tid)){};
}

// Ordinary output skips the console lease check.
bool locked_device(const sched::OpenFileDescription& open, bool output = false)
{
    const bool console = (open.console || open.input_console) && !(output && open.console && open.writable);
    return console || open.desktop || (open.node && open.node->display_node().kind != fs::DisplayNodeKind::none);
}

// Route scalar and vectored transfers against the same description the handler
// will use. A sibling can close the slot, so take a reference after dropping task.
void route_descriptor(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    i32 fd,
    SyscallRoute& route,
    bool writev = false
)
{
    using F = smp::KernelFamily;
    const bool single = kernel.scheduler().single_threaded(process);
    route.fd = fd;
    const auto* open = route.pinned.emplace(kernel.scheduler().pin_descriptor(process.resources(), fd, !single)).get();
    if (!open || !open->used)
    {
        // Bind even an empty pin: a replacement must not change EBADF.
        route.free = true;
        return;
    }
    if (open->control.kind == fs::ControlNodeKind::cpu_online)
    {
        if (route.named == smp::FreeSyscall::write || route.named == smp::FreeSyscall::pwrite64)
        {
            route.family = F::hotplug;
            route.free = true;
        }
        else
        {
            route.bail_out = true;
        }
        return;
    }
    // Module callbacks serialize themselves and can wait for CPU 0's worker.
    if (open->module_file)
    {
        route.family = F::fd;
        route.free = true;
        return;
    }
    const bool stream = open->unix_endpoint || open->unix_write_pipe != sched::invalid_description;
    if (stream || open->pipe != sched::invalid_description)
    {
        // Fresh vector calls count as fd. Resumes use the retained request's family.
        if (route.family != F::fd)
        {
            route.family = stream ? F::unix_socket : F::pipe;
        }
    }
    else if (open->pty_endpoint || open->console || open->input_console)
    {
        route.family = F::tty;
    }
    else if (open->native_udp_handle || open->native_tcp_handle)
    {
        route.family = F::net;
    }
    else if (open->native_shared_file || open->desktop || !open->node)
    {
        route.family = F::fd;
    }
    else if (!open->node->concurrent_io())
    {
        route.bail_out = true;
        return;
    }
    // Only the scalar file_io dispatcher supports concurrent regular-file calls.
    const bool output = writev || route.named == smp::FreeSyscall::write;
    route.free =
        !locked_device(*open, output) && (route.family == F::file_io || (single && !owns_call_state(process, thread)));
    route.bail_out = !route.free;
}

// Whether the ordinary handler works on the route's pin. The desktop, seat and
// socket handlers read the caller's slot themselves: under the kernel lock it is
// pinned again, since a sibling may have replaced it before the lock was taken.
bool binds_route_pin(const SyscallRoute& route)
{
    if (!route.pinned || route.free)
    {
        return route.pinned && route.family != smp::KernelFamily::file_io;
    }
    const auto* open = route.pinned->get();
    return open && !open->desktop && !open->native_udp_handle && !open->native_tcp_handle
           && !(open->node && open->node->display_node().kind != fs::DisplayNodeKind::none);
}

// A sibling can replace a socket while the caller waits for the kernel
// lock. A driver cannot drop that lock underneath the network gate.
void recheck_socket_route(Kernel& kernel, sched::ProcessControlBlock& process, SyscallRoute& route)
{
    if (!route.free && route.family == smp::KernelFamily::net && route.pinned)
    {
        auto current = kernel.scheduler().pin_descriptor(process.resources(), route.fd, true);
        if (current && current->module_file)
        {
            route.family = smp::KernelFamily::fd;
            route.pinned.emplace(std::move(current));
        }
    }
}

// Drops a route's pin (spec 3.6) with or without the kernel lock. A last
// reference (a sibling closed the slot during the call) releases the
// description's node, terminal, socket path or socket here: since WP7a each
// of those releases runs under its own lock (provider gates, tty,
// ofd_table, the network service gate), as a free close's does.
void drop_route_pin(SyscallRoute& route)
{
    route.pinned.reset();
}

// Revalidate once, then bind the checked pin through dispatch.
bool resume_module_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    SyscallRoute& route
)
{
    route.fd = thread.module_fd;
    route.family = smp::KernelFamily::fd;
    auto& pin = route.pinned.emplace(kernel.scheduler().pin_descriptor(process.resources(), route.fd, true));
    return pin && pin->module_file == thread.module_read;
}

// The single-threaded caller rule of the mm rows: a sibling thread's syscall
// origin record follows a replaced address space (SMP_SCALING_WP6.md).
void route_space(Kernel& kernel, const sched::ProcessControlBlock& process, SyscallRoute& route)
{
    route.free = kernel.scheduler().single_threaded(process);
    route.bail_out = !route.free;
}

// The I/O families WP7a takes off the kernel lock (spec 7).
[[nodiscard]] constexpr bool io_family(smp::KernelFamily family) noexcept
{
    using F = smp::KernelFamily;
    return family == F::fd || family == F::vfs || family == F::pipe || family == F::unix_socket || family == F::tty
           || family == F::net || family == F::poll;
}

// A replacement descriptor cannot change which immediate capture we own.
bool captured_socket(const sched::ThreadControlBlock& thread)
{
    return syscall_origins.has_tcp_immediate(thread) || syscall_origins.has_linux_udp_immediate(thread);
}

// Socket waits and immediate captures resume under the network gate.
bool owns_net_state(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    return thread.owner == process.pid() && (owns_udp_state(thread) || captured_socket(thread));
}

// The family of a socket call, which the generated Linux operation table
// does not number: AF_UNIX pathname, pair and message calls are unix, UDP
// and TCP calls are net.
template <lu::Profile Profile>
std::optional<smp::KernelFamily> linux_socket_family(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    u64 number
)
{
    using F = smp::KernelFamily;
    using Sockets = lu::SocketPairCodec<Profile>;
    using Messages = lu::UnixMessageCodec<Profile>;
    if (linux_unix_path_call<Profile>(thread.native_frame, kernel.scheduler(), process) != lu::UnixPathCall::none)
    {
        return F::unix_socket;
    }
    if (linux_udp_frame(kernel, process, thread) || tcp_immediate_frame(kernel, process, thread))
    {
        return F::net;
    }
    if (number == Sockets::numbers.direct || number == Messages::numbers.sendmsg || number == Messages::numbers.recvmsg)
    {
        return F::unix_socket;
    }
    if (Sockets::numbers.legacy_socketcall && number == Sockets::numbers.legacy_socketcall)
    {
        return F::net;
    }
    return std::nullopt;
}

std::optional<smp::KernelFamily> native_socket_family(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    using F = smp::KernelFamily;
    using N = syscall::Number;
    const auto call = hw::syscall(thread.native_frame);
    if (syscall_origins.has_tcp_immediate(thread))
    {
        return F::net;
    }
    // A stream read or write is identified by the descriptor route's pin.
    if (call.number == static_cast<uptr>(N::read) || call.number == static_cast<uptr>(N::write))
    {
        return std::nullopt;
    }
    if (native_unix_path_call(call, kernel.scheduler(), process) != lu::UnixPathCall::none)
    {
        return F::unix_socket;
    }
    if (tcp_immediate_frame(kernel, process, thread))
    {
        return F::net;
    }
    switch (static_cast<N>(call.number))
    {
        case N::socket:
        case N::bind:
        case N::sendto:
        case N::recvfrom:
            return F::net;
        case N::socketpair:
        case N::sendmsg:
        case N::recvmsg:
            return F::unix_socket;
        default:
            return std::nullopt;
    }
}

// Whether a ppoll or pselect6 call names a signal mask for its wait
// (pselect6: the pointer to its {mask, size} pair). An argument the frame
// does not carry counts as a mask.
template <lu::Profile Profile>
bool linux_wait_mask(const hw::UserFrame& frame, lu::Operation operation)
{
    const bool select = operation == lu::Operation::pselect6 || operation == lu::Operation::pselect6_time64;
    const auto call = lu::NativeBridge<Profile>::decode_call(frame, select ? 6 : 4);
    return !call || call.value().arguments[select ? 5 : 3] != 0;
}

// Other I/O families use the caller's slots directly. A single task snapshot
// decides both whether they can be inspected and whether the call can run free.
void route_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    SyscallRoute& route,
    i32 fd = -1,
    bool ioctl = false
)
{
    const bool single = kernel.scheduler().single_threaded(process);
    route.free = single && !owns_call_state(process, thread);
    if ((single || ioctl) && fd >= 0 && fd < static_cast<i32>(sched::max_process_fds))
    {
        auto pin = kernel.scheduler().pin_descriptor(process.resources(), fd, !single);
        if (ioctl && pin && pin->module_file)
        {
            route.fd = fd;
            route.pinned.emplace(std::move(pin));
            route.free = true;
        }
        else if (pin && locked_device(*pin.get()))
        {
            route.free = false;
        }
    }
    route.bail_out = !route.free;
}

template <lu::Profile P>
bool route_transfer_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    lu::ClassifiedCall<P> classified
)
{
    if (!linux_bootstrap::route_data_call(classified.socket()))
    {
        return false;
    }
    const auto args = lu::NativeBridge<P>::decode_call(thread.native_frame, 1);
    return thread.batch_installation
           || (args
               && kernel.scheduler().socket_provider(process.resources(), static_cast<i32>(args.value().arguments[0]))
                      == sched::SchedulerState::SocketProvider::route);
}

template <lu::Profile Profile>
SyscallRoute route_linux(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    lu::ClassifiedCall<Profile> classified = {}
)
{
    using Bridge = lu::NativeBridge<Profile>;
    using O = lu::Operation;
    using S = smp::FreeSyscall;
    SyscallRoute route;
    const u64 number = Bridge::syscall_number(thread.native_frame);
    if (classified.number() != number)
    {
        classified = lu::ClassifiedCall<Profile>{number};
    }
    const auto operation = classified.operation();
    route.family = dispatch_policy::linux_family(operation);
    if (route.family == smp::KernelFamily::identity)
    {
        route.named = operation == O::getpid ? S::getpid : S::gettid;
        route.free = !dispatch_policy::bkl_required<Profile>(operation);
        return route;
    }
    if (route.family == smp::KernelFamily::clock)
    {
        route.named =
            operation == O::clock_gettime || operation == O::clock_gettime32 || operation == O::clock_gettime64
                ? S::clock_gettime
                : S::clock_getres;
        route.clock64 = operation == O::clock_gettime64 || operation == O::clock_getres_time64;
        route.free = !dispatch_policy::bkl_required<Profile>(operation);
        return route;
    }
#if defined(OK_STEP_SIGNALS)
    if (route.family == smp::KernelFamily::timer)
    {
        route.free = !dispatch_policy::bkl_required<Profile>(operation);
        return route;
    }
#endif
    if (classified.socket_family() && captured_socket(thread))
    {
        route.family = smp::KernelFamily::net;
        if (operation == O::read || operation == O::write)
        {
            route.named = operation == O::read ? S::read : S::write;
        }
        if (!dispatch_policy::bkl_dispatch_forced)
        {
            route_io(kernel, process, thread, route);
        }
        return route;
    }
    if (route_transfer_call(kernel, process, thread, classified))
    {
        route.family = smp::KernelFamily::net;
        return route;
    }
    if (dispatch_policy::bkl_required<Profile>(operation))
    {
        // Socket calls have no generated row: their family's rule decides.
        if (classified.socket_family() && !dispatch_policy::bkl_dispatch_forced)
        {
            if (const auto socket = linux_socket_family<Profile>(kernel, process, thread, number))
            {
                route.family = *socket;
                route_io(kernel, process, thread, route);
            }
        }
        return route;
    }
    // The first four arguments are registers on every profile.
    const auto call = Bridge::decode_call(thread.native_frame, 4);
    if (!call)
    {
        return route;
    }
    const auto& a = call.value().arguments;
    const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
    switch (operation)
    {
        case O::read:
            route.named = S::read;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::write:
            route.named = S::write;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::pread64:
            route.named = S::pread64;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::pwrite64:
            route.named = S::pwrite64;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::lseek:
        case O::_llseek:
            route.named = S::lseek;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::fsync:
            route.named = S::fsync;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::fdatasync:
            route.named = S::fdatasync;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case O::mmap:
        case O::mmap2:
        {
            // A file mapping reads its description: only anonymous maps run free.
            constexpr u64 anonymous = Profile == lu::Profile::mips || Profile == lu::Profile::mips64 ? 0x800 : 0x20;
            if ((a[3] & anonymous) == 0)
            {
                route.bail_out = true;
                break;
            }
            route_space(kernel, process, route);
            break;
        }
        case O::munmap:
        case O::mprotect:
        case O::brk:
            route_space(kernel, process, route);
            break;
        case O::sched_getaffinity:
        case O::sched_setaffinity:
            // Another thread is found among every process, under the lock.
            route.free = static_cast<u32>(a[0]) == 0 || static_cast<u32>(a[0]) == thread.tid;
            route.bail_out = !route.free;
            break;
        case O::get_robust_list:
            route.free = static_cast<i32>(a[0]) == 0;
            route.bail_out = !route.free;
            break;
        case O::ppoll:
        case O::ppoll_time64:
        case O::pselect6:
        case O::pselect6_time64:
            // A signal mask for the wait is signal state, still under the lock.
            route_io(kernel, process, thread, route);
            if (route.free && linux_wait_mask<Profile>(thread.native_frame, operation))
            {
                route.free = false;
                route.bail_out = true;
            }
            break;
        case O::readv:
        case O::writev:
            route_descriptor(kernel, process, thread, fd, route, operation == O::writev);
            break;
        default:
            if (route.family == smp::KernelFamily::fd)
            {
                route_io(kernel, process, thread, route, fd, operation == O::ioctl);
            }
            else if (io_family(route.family) || operation == O::getrandom)
            {
                route_io(kernel, process, thread, route);
            }
            else
            {
                route.free = true;
            }
            break;
    }
    return route;
}

SyscallRoute route_native(Kernel& kernel, sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    using N = syscall::Number;
    using S = smp::FreeSyscall;
    SyscallRoute route;
    const auto call = hw::syscall(thread.native_frame);
    route.family = dispatch_policy::native_family(call.number);
    if (const auto socket = native_socket_family(kernel, process, thread))
    {
        route.family = *socket;
        if (call.number == static_cast<uptr>(N::read) || call.number == static_cast<uptr>(N::write))
        {
            route.named = call.number == static_cast<uptr>(N::read) ? S::read : S::write;
        }
        if (!dispatch_policy::bkl_dispatch_forced)
        {
            route_io(kernel, process, thread, route);
        }
        return route;
    }
    if (dispatch_policy::native_bkl_required(call.number))
    {
        return route;
    }
    const auto& a = call.arguments;
    const auto fd = static_cast<i32>(a[0]);
    switch (static_cast<N>(call.number))
    {
        case N::getpid:
            route.named = S::getpid;
            route.free = true;
            break;
        case N::gettid:
            route.named = S::gettid;
            route.free = true;
            break;
        case N::clock_gettime:
            route.named = S::clock_gettime;
            route.free = true;
            break;
        case N::clock_getres:
            route.named = S::clock_getres;
            route.free = true;
            break;
        case N::read:
            route.named = S::read;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::write:
            route.named = S::write;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::fsync:
            route.named = S::fsync;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::fdatasync:
            route.named = S::fdatasync;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::lseek:
            route.named = S::lseek;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::pread64:
            route.named = S::pread64;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::pwrite64:
            route.named = S::pwrite64;
            route_descriptor(kernel, process, thread, fd, route);
            break;
        case N::mmap:
            if ((a[3] & posix::map_ANONYMOUS) == 0)
            {
                route.bail_out = true;
                break;
            }
            route_space(kernel, process, route);
            break;
        case N::munmap:
        case N::mprotect:
        case N::brk:
            route_space(kernel, process, route);
            break;
        case N::sched_getaffinity:
        case N::sched_setaffinity:
            route.free = a[0] == 0 || a[0] == thread.tid;
            route.bail_out = !route.free;
            break;
        case N::readv:
        case N::writev:
            route_descriptor(kernel, process, thread, fd, route, static_cast<N>(call.number) == N::writev);
            break;
        default:
            if (route.family == smp::KernelFamily::fd)
            {
                route_io(kernel, process, thread, route, fd, static_cast<N>(call.number) == N::ioctl);
            }
            else if (io_family(route.family) || static_cast<N>(call.number) == N::getrandom)
            {
                route_io(kernel, process, thread, route);
            }
            else
            {
                route.free = true;
            }
            break;
    }
    return route;
}

// The family of a call dispatched under the kernel lock that was not routed
// as a new trap (a continuation, a kept trap, a delay-slot call): one of an
// unlocked row is a bail-out (a runtime reason sent it to the lock; never in
// a step that runs under the lock throughout, smp_unlocked=n), and a
// descriptor call is named by what its descriptor names. Holding the lock.
void refine_held_route(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    SyscallRoute& route,
    bool bail_outs,
    Classified classified = {}
)
{
    constexpr auto profile = lu::configured_native_profile();
    const bool linux = process.resources().personality == Personality::linux;
    u64 number{}, first{};
    if (linux)
    {
        const auto call = lu::NativeBridge<profile>::decode_call(thread.native_frame, 1);
        if (!call)
        {
            return;
        }
        number = call.value().number;
        first = call.value().arguments[0];
    }
    else
    {
        const auto call = hw::syscall(thread.native_frame);
        number = call.number;
        first = call.arguments[0];
    }
    if (linux && classified.number() != number)
    {
        classified = Classified{number};
    }
    const auto operation = classified.operation();
    const bool unlocked = linux ? dispatch_policy::linux_unlocked(operation) : dispatch_policy::native_unlocked(number);
    if (!unlocked)
    {
        return;
    }
    if (captured_socket(thread))
    {
        route.family = smp::KernelFamily::net;
    }
    else if (route.family == smp::KernelFamily::file_io)
    {
        SyscallRoute named;
        route_descriptor(kernel, process, thread, static_cast<i32>(static_cast<u32>(first)), named);
        route.family = named.family;
        if (named.pinned && *named.pinned
            && (named.pinned->get()->native_shared_file || named.pinned->get()->node
                || named.pinned->get()->module_file))
        {
            route.fd = named.fd;
            route.pinned.emplace(std::move(*named.pinned));
        }
    }
    // The descriptor's own family counts as a bail-out when it is converted
    // too, including a continuation that needed the locked path.
    route.bail_out =
        bail_outs
        && (dispatch_policy::converted(route.family)
            || route.family
                   == (linux ? dispatch_policy::linux_family(operation) : dispatch_policy::native_family(number)));
}

// A free descriptor call, as the kernel-lock path runs it (the same
// linux_file_io bodies), against the pinned description.
template <lu::Profile Profile>
i64 free_file_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    SyscallRoute& route,
    bool linux,
    bool& complete
)
{
    using S = smp::FreeSyscall;
    using Bridge = lu::NativeBridge<Profile>;
    using Codec = lu::Codec<Profile>;
    auto& posix = kernel.posix();
    const auto* pin = route.pinned ? &*route.pinned : nullptr;
    auto* pinned = pin ? pin->get() : nullptr;
    const posix::PosixService::FileBinding binding(posix, route.fd, pin);
    linux_file_io::ProcessAccess access{posix, process.resources(), route.fd, pinned};
    const auto name = route.named.value_or(S::count);
    const auto rw = [&](bool writing, uptr address, usize size) -> i64
    {
        // The Linux path checks the access mode first; both fail a closed
        // descriptor with EBADF.
        if (!pinned || (linux && (writing ? !pinned->writable : !pinned->readable)))
        {
            return -9;
        }
        return file_io::begin<Profile>(
            kernel,
            process,
            *pin,
            route.fd,
            {file_io::Kind::sequential, writing, address, size},
            complete
        );
    };
    if (!linux)
    {
        const auto call = hw::syscall(thread.native_frame);
        const auto& a = call.arguments;
        if (name == S::fsync || name == S::fdatasync)
        {
            return file_io::sync(kernel, process, route.fd, false, complete);
        }
        if (name == S::read || name == S::write)
        {
            return rw(name == S::write, a[1], a[2]);
        }
        // lseek, pread64, pwrite64: the native dispatcher's marshalling.
        return dispatch(kernel, process.pid(), call, complete, true);
    }
    const u64 number = Bridge::syscall_number(thread.native_frame);
    constexpr usize positioned = Codec::profile.word_bytes == 8 ? 4 : (Codec::profile.aligned_64bit_pairs ? 6 : 5);
    const bool llseek =
        Codec::syscall_number(lu::Operation::_llseek) && number == *Codec::syscall_number(lu::Operation::_llseek);
    const usize count = name == S::pread64 || name == S::pwrite64  ? positioned
                        : llseek                                   ? 5
                        : name == S::fsync || name == S::fdatasync ? 1
                                                                   : 3;
    const auto& space = process.resources().native_space;
    auto decoded = Bridge::decode_call_copying_stack(
        thread.native_frame,
        count,
        [&](uptr address, std::span<u8> destination)
        { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
    );
    if (!decoded)
    {
        return -14;
    }
    const auto& a = decoded.value().arguments;
    switch (name)
    {
        case S::read:
        case S::write:
            return rw(name == S::write, static_cast<uptr>(a[1]), static_cast<usize>(a[2]));
        case S::pread64:
        case S::pwrite64:
        case S::lseek:
            if (!pin)
            {
                return name == S::lseek
                           ? linux_file_io::linux_lseek<Profile>(access, llseek, decoded.value())
                           : linux_file_io::linux_positioned_io<Profile>(access, name == S::pwrite64, decoded.value());
            }
            return file_io::linux_offset<Profile>(
                kernel,
                process,
                *pin,
                route.fd,
                decoded.value(),
                name == S::lseek,
                llseek,
                name == S::pwrite64,
                complete
            );
        case S::fsync:
        case S::fdatasync:
            return file_io::sync(kernel, process, route.fd, false, complete);
        default:
            return -38;
    }
}

// The provider publishes once while the capture is live. Both paths
// already hold the signal gate when TCP can arm a wait or raise SIGPIPE.
void dispatch_captured_socket(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool* local = nullptr
)
{
    if (syscall_origins.has_tcp_immediate(thread))
    {
        if (const auto status = tcp_immediate_runtime.dispatch(kernel, process, thread, local); !status)
        {
            runtime_failure = status;
            started = false;
        }
    }
    else if (const auto status = dispatch_linux_udp(kernel, process, thread, local); !status)
    {
        static_cast<void>(linux_udp_receive_invariant(status));
    }
}

// A free syscall's body: the descriptor calls above, every other unlocked
// row through the personality's ordinary dispatcher in its free mode.
i64 free_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    SyscallRoute& route,
    bool& complete,
    u64 monotonic = 0,
    Classified classified = {},
    [[maybe_unused]] bool* signal_frame = nullptr
)
{
    constexpr auto profile = lu::configured_native_profile();
    const auto pid = process.pid();
    const bool linux = process.resources().personality == Personality::linux;
    if (route.family == smp::KernelFamily::identity)
    {
        return static_cast<i64>(route.named == smp::FreeSyscall::getpid ? pid : thread.tid);
    }
    if (linux && route.family == smp::KernelFamily::clock)
    {
        const auto call = lu::NativeBridge<profile>::decode_call(thread.native_frame, 2);
        if (!call)
        {
            return -14;
        }
        // CPU clocks still need the scheduler's process/thread snapshot.
        if (static_cast<u32>(call.value().arguments[0]) < 2)
        {
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(clock);
#endif
            return linux_file_io::linux_clock_record<profile>(
                process.resources().native_space,
                call.value(),
                route.named == smp::FreeSyscall::clock_getres,
                route.clock64,
                monotonic
            );
        }
    }
    if (!linux && route.named == smp::FreeSyscall::clock_gettime && monotonic)
    {
        const auto call = hw::syscall(thread.native_frame);
        if (call.arguments[0] == 1)
        {
            const posix::ClockTime result{
                static_cast<i64>(monotonic / 1000000000),
                static_cast<i64>(monotonic % 1000000000)
            };
            return uaccess::copy_to_user(process.resources().native_space, call.arguments[1], &result, sizeof(result))
                       ? 0
                       : -14;
        }
    }
    if (const auto& call = route.continuation; call.object.pool)
    {
        return call.writing ? resume_pipe_write(kernel, process, call.object, complete)
                            : resume_pipe_read(kernel, process, call.object, complete);
    }
    if (route.family == smp::KernelFamily::file_io)
    {
        return free_file_call<profile>(kernel, process, thread, route, linux, complete);
    }
    if (route.family == smp::KernelFamily::hotplug)
    {
        // write and pwrite64 take (fd, buffer, count) first on every profile;
        // the offset of pwrite64 is ignored, as the locked route ignores it.
        const auto* pinned = route.pinned ? route.pinned->get() : nullptr;
        if (!pinned || !pinned->writable)
        {
            return -9;
        }
        uptr buffer{};
        usize count{};
        if (linux)
        {
            const auto call = lu::NativeBridge<profile>::decode_call(thread.native_frame, 3);
            if (!call)
            {
                return -14;
            }
            constexpr u64 mask = lu::Codec<profile>::word_mask;
            buffer = static_cast<uptr>(call.value().arguments[1] & mask);
            count = static_cast<usize>(call.value().arguments[2] & mask);
        }
        else
        {
            const auto call = hw::syscall(thread.native_frame);
            buffer = call.arguments[1];
            count = call.arguments[2];
        }
        return cpu_control_write(kernel, pid, pinned->control.index, buffer, count, complete);
    }
    if (route.family == smp::KernelFamily::net && captured_socket(thread))
    {
        if (const auto status = direct_socket(kernel, process, thread, route.socket_published))
        {
            if (!*status)
            {
                fail_runtime(*status);
            }
            complete = false;
            return 0;
        }
        std::optional<SignalHold> signals;
        if (syscall_origins.has_tcp_immediate(thread))
        {
            signals.emplace();
        }
        complete = false;
        dispatch_captured_socket(kernel, process, thread, &route.socket_published);
        return 0;
    }
    std::optional<net::ServiceScope> net_service;
    if (route.family == smp::KernelFamily::net)
    {
        net_service.emplace();
    }
    if (route.family == smp::KernelFamily::net
        && (tcp_immediate_frame(kernel, process, thread) || (linux && linux_udp_frame(kernel, process, thread))))
    {
        return -9;
    }
    const auto native = [&](hw::Syscall call, bool& done) { return dispatch(kernel, pid, call, done, true); };
#if defined(OK_STEP_SIGNALS)
    if (linux && route.family == smp::KernelFamily::timer)
    {
        i64 result{};
        if (private_timer_call(kernel, process, thread, result))
        {
            return result;
        }
        static_cast<void>(smp::request_locked_retry());
        return 0;
    }
    // The signal calls (WP7b) run under the signal gate the step holds; the
    // locked route runs private_signal_call first in the same way.
    if (linux && route.family == smp::KernelFamily::signal)
    {
        using Bridge = lu::NativeBridge<profile>;
        if (classified.number() != Bridge::syscall_number(thread.native_frame))
        {
            classified = Classified{Bridge::syscall_number(thread.native_frame)};
        }
        if (classified.operation() == lu::Operation::rt_sigprocmask)
        {
            const auto call = Bridge::decode_call(thread.native_frame, 4);
            if (!call)
            {
                return -14;
            }
            const auto& a = call.value().arguments;
            const auto& space = process.resources().native_space;
            return update_signal_mask<profile>(
                thread.native_signal_mask,
                static_cast<i32>(a[0]),
                a[1],
                a[2],
                a[3],
                [&](u64 address, std::span<std::byte> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
                [&](u64 address, std::span<const std::byte> bytes)
                { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
            );
        }
        if (i64 result{}; private_signal_call(kernel, process, thread, complete, result, signal_frame))
        {
            return result;
        }
    }
#endif
    if (linux)
    {
        const auto result = linux_bootstrap::dispatch<profile, file_io::linux_offset<profile>, file_io::FileCalls>(
            kernel,
            pid,
            thread.native_frame,
            complete,
            native,
            {},
            classified
        );
        if (!complete
            && (route.family == smp::KernelFamily::unix_socket || route.family == smp::KernelFamily::fd
                || route.family == smp::KernelFamily::vfs)
            && !pipe_continuation(thread).object.pool)
        {
            bind_descriptor_wait(kernel, process, thread);
        }
        return result;
    }
    return dispatch(kernel, pid, hw::syscall(thread.native_frame), complete, true);
}

// A retained pipe call resumes from its pin, even after a readiness
// wake that lost its data to another reader.
bool resume_needs_lock(
    Kernel& kernel,
    const sched::SchedulerState::Picked& picked,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    if (kernel.scheduler().exit_pending(process.pid()) || thread.syscall_deferred)
    {
        return true;
    }
#if defined(OK_STEP_SIGNALS)
    // A free continuation would bypass the timer and signal checks at resume.
    if (thread.syscall_pending && kernel.scheduler().earliest_deadline() != ~u64{0})
    {
        const auto key = sched::deadline_thread_keys + process.process_slot();
        if (const auto deadline = kernel.scheduler().deadline_of(key); deadline != ~u64{0})
        {
            const auto sample = arch::monotonic_nanoseconds();
            if (!sample || deadline <= sample.value())
            {
                return true;
            }
        }
    }
#endif
    if (thread.syscall_pending && pipe_continuation(thread).object.pool)
    {
        return dispatch_policy::bkl_dispatch_forced || !kernel.scheduler().single_threaded(process);
    }
    if (picked.probed || (thread.syscall_pending && !free_owned_wait(thread)))
    {
        return true;
    }
#if !defined(OK_KERNEL_FREESTANDING)
    // The hosted step models arm waits without a trapped syscall (no
    // syscall_pending): their resumes stay under the lock.
    if (!thread.syscall_pending)
    {
        return true;
    }
#endif
#if defined(OK_STEP_SIGNALS)
    if (private_signal_maybe_pending(kernel, process, thread))
    {
        return true;
    }
#endif
    return false;
}

// Read under the network gate, even for changes that predate this turn.
bool udp_work_pending(Kernel& kernel)
{
    return kernel.native_udp().changes_pending() || udp_executor_wake_owed(kernel, true);
}

// The first completed call checks work already present at admission. Later
// posts invalidate the whole turn, including any cached future deadline.
struct ReturnBudget
{
    static constexpr unsigned max_entries = 256;
    static constexpr unsigned max_stalled = 32;
    u64 start;
    u64 deadline;
    smp::CpuId cpu;
    unsigned entries{1};
    u64 sample{};
    u64 previous{start};
    unsigned stalled{};
    std::optional<i64> committed{};
    bool file_pending{};
    StepLock* step_lock{};
    bool wait_return{};
    bool committed_locked{};
    bool handled_fault{};
    u32 translations{};
    smp::FreeSyscall transfer{smp::FreeSyscall::count};
    smp::KernelFamily committed_family{smp::KernelFamily::pipe};
    Classified classified{};
    memory::KernelEntryStackPool::RepeatEdges edges{};

    bool within(u64 now) const
    {
        return now && now >= previous && now < deadline;
    }

    [[gnu::noinline]] bool initial(
        Kernel& kernel,
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        [[maybe_unused]] bool mask_checked
    )
    {
        auto& scheduler = kernel.scheduler();
        if (
            smp::return_work[0].pending() || !scheduler.limit_turn(0, thread, start, deadline)
            || interrupt::platform_irq_pending() || interrupt::events_posted() || smp::hotplug::pending()
            || sched::kernel_tasks_pending() || (!wait_return && display_service_due()) || scheduler.job_work_pending()
            || mapped_files_pending() || file_io::poll_pending.load(std::memory_order_acquire)
            || sched::terminal_outbox_pending.load(std::memory_order_acquire)
#ifdef OK_KERNEL_FREESTANDING
            || audio::drain_pending()
#endif
        )
        {
            return false;
        }
#if defined(OK_STEP_SIGNALS)
        {
            const SignalHold signals;
            if (private_timer_review_pending()
                || (!mask_checked && private_signal_maybe_pending(kernel, process, thread)))
            {
                return false;
            }
        }
#else
        static_cast<void>(process);
#endif
        {
            const net::ServiceScope net;
            if (udp_work_pending(kernel))
            {
                return false;
            }
            const auto network = kernel.network_deadline();
            if (network < deadline)
            {
                deadline = network;
            }
        }
        if (display_service_due())
        {
            // An active seat needs service between entries. A completed
            // wait can do that work here without putting its owner back
            // on the run queue. The next trap ends this turn.
            if (!wait_return || !step_lock || !step_lock->try_take())
            {
                return false;
            }
            const bool served = !step_lock->take_for(process.pid()) && display_service(kernel);
            step_lock->release();
            if (!served)
            {
                return false;
            }
            sample = scheduler.accounting_now();
            entries = max_entries - 1;
        }
        const auto timer = sched::kernel_timer_deadline();
        if (timer < deadline)
        {
            deadline = timer;
        }
        return true;
    }

    [[gnu::noinline]] bool secondary(
        Kernel& kernel,
        [[maybe_unused]] const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        [[maybe_unused]] bool mask_checked
    )
    {
        return kernel.scheduler().limit_turn(cpu, thread, start, deadline) && !interrupt::platform_irq_pending()
#if defined(OK_STEP_SIGNALS)
               && (mask_checked || !private_signal_maybe_pending(kernel, process, thread))
#endif
               && smp::cpu_record(cpu).state.load(std::memory_order_acquire)
                      != static_cast<u8>(smp::CpuState::stopping);
    }

    [[gnu::always_inline]] bool available(
        Kernel& kernel,
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        bool immediate = false,
        [[maybe_unused]] bool mask_checked = false
    )
    {
        if ((!immediate && entries == max_entries) || native_shutdown_pending()
            || steps_closed.load(std::memory_order_acquire)
            || file_io::stops[process.process_slot()].load(std::memory_order_acquire)
            || (cpu ? !secondary(kernel, process, thread, mask_checked)
                    : entries == 1 && !initial(kernel, process, thread, mask_checked)))
        {
            return false;
        }
        if (immediate)
        {
            sample = kernel.scheduler().accounting_now();
        }
        stalled = sample == previous ? stalled + 1 : 0;
        if (!within(sample) || stalled >= max_stalled)
        {
            return false;
        }
        previous = sample;
        ++entries;
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(checking);
#endif
        return !smp::return_work[cpu].pending();
    }
};

std::atomic<bool> interrupt_reported{}, timer_reported{};
// Each CPU owns its pointer for one non-reentrant backend call.
constinit std::array<ReturnBudget*, smp::max_cpus> budgets{};

// A peer woken on this word can pass it back before the waker parks.
// Predict only a scheduling point. Never infer a wait or a result.
struct FutexHandoff
{
    u64 pid{}, tid{}, stamp{};
    uptr address{};

    bool give_way(
        const sched::SchedulerState& scheduler,
        const ReturnBudget& budget,
        u64 owner,
        u64 caller,
        uptr word,
        u64 woken
    )
    {
        bool reply = false;
        if (!woken && pid == owner && tid != caller && address == word
            && budget.sample - stamp < sched::fair_granule_ns)
        {
            const auto& queue = scheduler.run_queue(budget.cpu);
            reply = queue.size() == 1 && queue.any([&](sched::ThreadHandle peer) { return peer.tid == tid; });
        }
        *this = woken == 1 || reply ? FutexHandoff{owner, caller, budget.sample, word} : FutexHandoff{};
        return reply;
    }
};

// Written only by this CPU's non-reentrant backend.
constinit std::array<FutexHandoff, smp::max_cpus> futex_handoffs{};

template <usize Width>
bool repeat_output(const hw::AddressSpace& space, uptr address, const void* bytes)
{
#if defined(OK_ARCH_TARGET_X86_64) && defined(OK_KERNEL_FREESTANDING)
    static_assert(Width == 8 || Width == 16);
    if constexpr (Width == 8)
    {
        return hw::write_mask_word(space, address, bytes);
    }
    return hw::write_clock_pair(space, address, bytes);
#else
    return hw::copy_to_user(space, address, bytes, Width).ok();
#endif
}

#if defined(OK_STEP_SIGNALS)
// The caller holds the signal gate. Stage the mask until admission and the
// last fallible copy, so a slow retry still sees the original arguments.
[[gnu::noinline]] bool repeat_mask(
    ReturnBudget& budget,
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    const hw::UserFrame& frame
)
{
    constexpr auto profile = lu::configured_native_profile();
    using Codec = SignalMaskCodec<profile>;
    using Bridge = lu::NativeBridge<profile>;
    const auto output = static_cast<uptr>(Bridge::argument<2>(frame));
    // A cross-page write could partially overwrite an aliased input before recovery.
    if (output && hw::page_size - output % hw::page_size < Codec::bytes)
    {
        return false;
    }
    const auto& space = process.resources().native_space;
    auto next = thread.native_signal_mask;
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
    std::optional<smp::KernelWindow> window;
    std::byte* oldset{};
#endif
    if (update_signal_mask<profile>(
            next,
            static_cast<i32>(Bridge::argument<0>(frame)),
            Bridge::argument<1>(frame),
            0,
            Bridge::argument<3>(frame),
            [&](u64 address, std::span<std::byte> bytes)
            {
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
                // Only later CPU 0 admissions sample the clock and work without taking a lock.
                if (output && !budget.cpu && budget.entries > 1 && hw::same_word_page(address, output))
                {
                    window.emplace(space.root);
                    oldset = hw::read_word_pair(space, address, output, bytes.data());
                    return oldset != nullptr;
                }
#endif
#if defined(OK_ARCH_TARGET_X86_64) && defined(OK_KERNEL_FREESTANDING)
                static_assert(Codec::bytes == 8);
                return hw::read_mask_word(space, address, bytes.data());
#else
                return hw::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()).ok();
#endif
            },
            [](u64, std::span<const std::byte>) { return false; }
        ))
    {
        return false;
    }
    // The canonical thread and process slots were checked before taking the gate.
    const auto& directed = private_signal_queues[thread.entry_stack.slot];
    const auto& shared = private_signal_actions[process.process_slot()].shared;
    if (directed.maybe_pending() || shared.maybe_pending())
    {
        const auto local = directed.pending_mask(), group = shared.pending_mask();
        for (usize i = 0; i < next.words.size(); ++i)
        {
            const auto blocked = thread.native_signal_mask.words[i] & next.words[i];
            if ((local.words[i] | group.words[i]) & ~blocked)
            {
                return false;
            }
        }
    }
    if (!budget.available(kernel, process, thread, true, true))
    {
        return false;
    }
    if (output)
    {
        const auto old = Codec::encode(thread.native_signal_mask);
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
        if (oldset)
        {
            static_assert(Codec::bytes == sizeof(u64));
            __builtin_memcpy(oldset, old.data(), old.size());
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(mask_pairs);
#endif
        }
        else
#endif
            if (!repeat_output<Codec::bytes>(space, output, old.data()))
        {
            return false;
        }
    }
    thread.native_signal_mask = next;
    return true;
}
#endif

bool empty_wake(u64 pid, uptr output)
{
    // Only the admitted WAKE takes the bucket. An empty list under the lock
    // is its linearization point even when a WAIT races publication.
    const auto index = futex_address_bucket(FutexKeyDomain::private_address_space, pid, output);
    const FutexBucketTable::Guard guard{futex_buckets, index};
    return !futex_buckets[index].head;
}

template <lu::Profile Profile>
bool resident_futex_timeout(const hw::AddressSpace& space, uptr address, lu::Operation op)
{
    using Codec = lu::Codec<Profile>;
    const auto format = Codec::profile.word_bytes == 8 || op == lu::Operation::futex_time64
                            ? lu::TimeFormat::kernel_timespec
                            : lu::TimeFormat::legacy_timespec;
    const auto size = Codec::timespec_size(format);
    std::array<u8, 16> bytes;
    if (!hw::copy_from_user(space, bytes.data(), address, size))
    {
        return false;
    }
    const auto interval = Codec::decode_timespec({bytes.data(), size}, format);
    return interval && interval.value().seconds >= 0;
}

bool repeat_clock(const sched::ProcessControlBlock& process, uptr output, bool wide, u64 now)
{
    constexpr auto profile = lu::configured_native_profile();
    using Codec = lu::Codec<profile>;
    const auto format = wide ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;

    std::array<u8, 16> bytes{};
    const auto size = Codec::timespec_size(format);
    // Recovery can enter a provider. Spill FP and take the normal path first.
    if (!Codec::encode_timespec(
            {bytes.data(), size},
            format,
            {static_cast<i64>(now / 1000000000), static_cast<i64>(now % 1000000000)}
        ))
    {
        return false;
    }
    const auto& space = process.resources().native_space;
    if (!(wide ? repeat_output<Codec::timespec_size(lu::TimeFormat::kernel_timespec)>(space, output, bytes.data())
               : repeat_output<Codec::timespec_size(lu::TimeFormat::legacy_timespec)>(space, output, bytes.data())))
    {
        return false;
    }
#ifdef OK_SERVICE_POINT
    OK_SERVICE_POINT(clock);
#endif

    return true;
}

// No sibling can replace the installed description. Publish to stop and
// exec, but only construct a continuation if a checkpoint actually parks.
[[gnu::noinline]] std::optional<i64> repeat_file(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    const hw::UserFrame& frame,
    smp::FreeSyscall name,
    ReturnBudget& budget
)
{
    using S = smp::FreeSyscall;
    constexpr auto profile = lu::configured_native_profile();
    using Bridge = lu::NativeBridge<profile>;
    using Codec = lu::Codec<profile>;
    const bool writing = name == S::pwrite64;
    const bool syncing = name == S::fsync || name == S::fdatasync;
    constexpr usize arguments = Codec::profile.word_bytes == 8 ? 4 : (Codec::profile.aligned_64bit_pairs ? 6 : 5);
    auto call = Bridge::decode_call_copying_stack(
        frame,
        syncing ? 1 : arguments,
        [](uptr, std::span<u8>) { return Status::fault("stack arguments need a capture"); }
    );
    if (!call
        || (!syncing
            && (!call.value().arguments[2] || call.value().arguments[2] > hw::page_size
                || call.value().arguments[2] > sched::pipe_capacity)))
    {
        return {};
    }
    auto& scheduler = kernel.scheduler();
    const auto fd = static_cast<i32>(call.value().arguments[0]);
    auto pin = scheduler.pin_descriptor(process.resources(), fd, writing || syncing);
    if (!pin || !pin->node || !pin->node->concurrent_io() || pin->module_file || pin->native_shared_file
        || locked_device(*pin.get()) || pin->control.kind != fs::ControlNodeKind::none
        || pin->pipe != sched::invalid_description || pin->unix_write_pipe != sched::invalid_description
        || pin->pty_endpoint || pin->unix_endpoint || pin->unix_datagram || pin->native_udp_handle
        || pin->native_tcp_handle || pin->console || pin->input_console || pin->desktop)
    {
        return {};
    }
    const bool ram = pin->node->ram_node();
    if (const auto backing = kernel.vfs().shm_file(pin->node))
    {
        // New RAM files use the boot store. Keep the node pin and its
        // ordinary provider path, including seal checks under the store lock.
        if (!ram || scheduler.shared_memory_files() != &shared_files)
        {
            return {};
        }
        const auto info = shared_files.info(backing);
        if (!info || !info.value().named)
        {
            return {};
        }
    }
    if (ram
        && (!pin->used || static_cast<fs::RamNode*>(pin->node)->type() != fs::NodeType::regular
            || scheduler.shutdown_admission_closed()))
    {
        return {};
    }
    if (!ram && (!fs::mapped::provider || !fs::mapped::provider->transfer || !pin->node->page_cache()))
    {
        return {};
    }
    const auto index = process.thread_index(thread);
    auto& request = file_io::requests[index];
    if (request.caller.tid || file_io::exec_drain[process.process_slot()])
    {
        return {};
    }
    file_io::publish(request, {process.pid(), thread.tid}, index);
    request.admitted = true;
    request.writer = writing ? sched::lock_file_key(pin.id(), *pin.get()) : 0;
    const bool admitted = file_io::acquire(scheduler, request, false) && request.owns;
    std::optional<i64> result;
    if (admitted)
    {
        linux_file_io::ProcessAccess access{kernel.posix(), process.resources(), fd, pin.get()};
        if (ram)
        {
            // A single RAM chunk has no checkpoint or continuation.
            result = syncing ? file_io::sync_result(pin->node->sync(), false)
                             : linux_file_io::linux_positioned_io<profile>(access, writing, call.value());
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(ram_calls);
#endif
        }
        else
        {
            auto& sync = request.sync;
            sync.started = budget.sample;
            sync.yield = file_io::sync_slice;
            {
                const fs::SyncScope scope(pin->node, sync);
                if (syncing)
                {
                    result = file_io::sync_result(pin->node->sync(), false);
                }
                else
                {
                    file_io::Slice slice{scheduler, request};
                    result = linux_file_io::linux_positioned_io<profile>(
                        access,
                        writing,
                        call.value(),
                        [&](i32, uptr address, usize size, u64 offset, u64 limit)
                        {
                            return linux_file_io::positioned_rw<posix::PositionedWritePolicy::linux_append>(
                                access,
                                writing,
                                fd,
                                address,
                                size,
                                offset,
                                limit,
                                slice
                            );
                        }
                    );
                }
            }
            if (sync.retry)
            {
                // No data crossed the gate. The captured path can join afresh.
                result.reset();
            }
            else if (sync.mount)
            {
                // Only a write or barrier can own a checkpoint. All input
                // is consumed. Wait registration must follow frame capture.
                request.description = pin.take_reference();
                request.fd = fd;
                request.call.kind = syncing ? file_io::Kind::sync : file_io::Kind::linux_positioned;
                request.call.writing = writing;
                request.call.size = syncing ? 0 : static_cast<usize>(call.value().arguments[2]);
                request.unlocked = true;
                budget.file_pending = true;
                return 0;
            }
            sync = {};
            request.progress = {};
        }
        file_io::drop_claims(scheduler, request);
    }
    request.caller = {};
    request.owns = request.admitted = false;
    request.writer = 0;
    request.index = 0;
    file_io::active[index].store(0, std::memory_order_release);
    return result;
}

bool retain_call(const sched::ProcessControlBlock& process, const hw::UserFrame& frame, Classified classified)
{
    using N = syscall::Number;
    if (process.resources().personality == Personality::native)
    {
        const auto n = static_cast<N>(hw::syscall(frame).number);
        return n != N::exit && n != N::exit_group && n != N::execve && n != N::sched_yield && n != N::power_prepare
               && n != N::power_commit;
    }
    using O = lu::Operation;
    const auto op = classified.operation();
    // Handler and return admission may require a completely inactive lease.
    if (op == O::kill && static_cast<u32>(hw::syscall(frame).arguments[0]) == process.pid())
    {
        return false;
    }
    // A vfork caller must pass through put_prev even if it has return budget left.
    if (classified.number() == lu::LinuxNumbers<lu::configured_native_profile()>::clone3)
    {
        return false;
    }
    if (op == O::clone)
    {
        const auto call = lu::NativeBridge<lu::configured_native_profile()>::decode_call(frame, 1);
        return call && !(call.value().arguments[0] & 0x4000); // CLONE_VFORK
    }
    return op != O::vfork && op != O::exit && op != O::exit_group && op != O::execve && op != O::execveat
           && op != O::sched_yield && op != O::rt_sigreturn && op != O::sigreturn;
}

struct RetainedEntry
{
    memory::KernelEntryStackHandle lease{};
    memory::KernelEntryStackOwner owner{};
    smp::CpuId cpu{};
    bool held{};

    void end()
    {
        if (std::exchange(held, false))
        {
            if (const auto status = entry_stacks.deactivate_entry(lease, owner, cpu); !status)
            {
                fail_runtime(status);
            }
        }
    }

    ~RetainedEntry()
    {
        end();
    }
};
} // namespace

bool runtime_detail::return_window_open(smp::CpuId cpu, u64 now)
{
    const auto* budget = budgets[cpu];
    return !budget || budget->entries == 1 || budget->within(now);
}

void runtime_detail::record_return_time(smp::CpuId cpu, u64 now)
{
    if (auto* budget = budgets[cpu])
    {
        budget->sample = now;
    }
}

namespace
{
// The step has the sole live caller. Keep the ordinary desktop lock order
// and take the counted pin again under the kernel lock. Never register a
// wait here: a failed attempt leaves the counter untouched for dispatch.
std::optional<i64> try_counter(RepeatContext& context, i32 fd, u16 description, uptr address, bool writing)
{
    auto& scheduler = context.kernel.scheduler();
    auto& resources = context.slot.process->resources();
    auto pin = scheduler.pin_descriptor(resources, fd, true, description);
    if (!pin || !pin->used || pin->desktop.kind != sched::DesktopKind::eventfd)
    {
        return {};
    }
    const auto& space = resources.native_space;
    u64 word;
    // Like desktop_io, validate the entire range before consuming a value.
    // Leave nonresident ranges to capture before attempting any transfer.
    if (!smp::check_class_wait("eventfd user range under a spin lock")
        || !hw::user_range(space, address, sizeof(word), !writing))
    {
        return {};
    }
    if (writing)
    {
        if (!hw::copy_from_user(space, &word, address, sizeof(word))
            || !scheduler.eventfd_write(description, word, false))
        {
            return {};
        }
    }
    else
    {
        auto read = scheduler.eventfd_read(description, false);
        if (!read)
        {
            return {};
        }
        word = read.value();
        // A page aged after validation. The read already consumed the value.
        if (!uaccess::copy_to_user(space, address, &word, sizeof(word)))
        {
            return -14;
        }
    }
    return sizeof(word);
}

[[gnu::always_inline]] inline bool finished_repeat(
    ReturnBudget* direct_budget,
    smp::CpuId cpu,
    u64& last_trap,
    smp::KernelFamily family,
    smp::FreeSyscall name
)
{
    using S = smp::FreeSyscall;
    last_trap = direct_budget->sample;
    smp::detail::owner_add(entry_cpus[cpu].syscalls);
    auto& stats = smp::free_cpus[cpu];
    smp::detail::owner_add(stats.free_syscalls);
    smp::detail::owner_add(stats.free_families[static_cast<usize>(family)]);
    if (name != S::count)
    {
        smp::detail::owner_add(stats.named[static_cast<usize>(name)]);
    }
#ifdef OK_RETURN_POINT
    OK_RETURN_POINT(admitted);
#endif
    return true;
}

} // namespace

bool runtime_detail::RepeatContext::repeat_immediate(const hw::Trap& trap, u64& last_trap)
{
    constexpr auto profile = lu::configured_native_profile();
    using O = lu::Operation;
    using S = smp::FreeSyscall;
    auto* direct_budget = budgets[cpu];
    if (!direct_budget || direct_budget->entries >= ReturnBudget::max_entries || !trap.kernel_stack_pointer)
    {
        return false;
    }
    if (!RestartAdapter<profile>::syscall_trap(trap))
    {
#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
        if (trap.kind == hw::TrapKind::page_fault && trap.vector == 14 && slot.pid == pid && slot.tid == tid
            && slot.process && slot.thread && slot.process->resources().personality == Personality::linux)
        {
            checked_owner = false;
            return repeat_other(trap, last_trap, O::count);
        }
#endif
        return false;
    }
    using Bridge = lu::NativeBridge<profile>;
    using F = smp::KernelFamily;
    const auto number = Bridge::syscall_number(frame);
    const auto op = lu::LinuxNumbers<profile>::lookup(number);
    if (checked_owner)
    {
        const auto& process = *slot.process;
        auto& thread = *slot.thread;
        const auto scalar = [&]<F family>() __attribute__((always_inline))
        {
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(scalar);
#endif
            if (!runtime_failure || !started
                || !direct_budget->edges.still_active(view, trap.kernel_stack_pointer, thread.kernel_stack_top))
            {
                direct_budget->entries = ReturnBudget::max_entries;
                return false;
            }
#if defined(OK_STEP_SIGNALS)
            if constexpr (family == F::signal)
            {
                if (!signal_gate.try_enter())
                {
                    return false;
                }
                const bool done = repeat_mask(*direct_budget, kernel, process, thread, frame);
                signal_gate.leave();
                if (!done)
                {
                    direct_budget->entries = ReturnBudget::max_entries;
                    return false;
                }
            }
            else
#endif
                if (!direct_budget->available(kernel, process, thread, true))
            {
                direct_budget->entries = ReturnBudget::max_entries;
                return false;
            }
            if constexpr (family == F::futex)
            {
                if (!empty_wake(pid, static_cast<uptr>(Bridge::argument<0>(frame))))
                {
                    --direct_budget->entries;
                    return false;
                }
            }
            if constexpr (family == F::clock)
            {
                if (!repeat_clock(
                        process,
                        static_cast<uptr>(Bridge::argument<1>(frame)),
                        op == O::clock_gettime64,
                        direct_budget->sample
                    ))
                {
                    direct_budget->entries = ReturnBudget::max_entries;
                    return false;
                }
            }
            const u64 value = family == F::identity ? (op == O::getpid ? pid : tid) : 0;
            if (!Bridge::encode_return(frame, {value, 0}))
            {
                direct_budget->entries = ReturnBudget::max_entries;
                return false;
            }
            const auto name = family == F::identity ? (op == O::getpid ? S::getpid : S::gettid)
                              : family == F::clock  ? S::clock_gettime
                                                    : S::count;
            return finished_repeat(direct_budget, cpu, last_trap, family, name);
        };
        if ((op == O::getpid || op == O::gettid) && !dispatch_policy::bkl_required<profile>(op))
        {
            return scalar.template operator()<F::identity>();
        }
        if ((op == O::clock_gettime || op == O::clock_gettime32 || op == O::clock_gettime64)
            && !dispatch_policy::bkl_required<profile>(op) && static_cast<u32>(Bridge::argument<0>(frame)) == 1)
        {
            return scalar.template operator()<F::clock>();
        }
        if ((op == O::futex || op == O::futex_time64) && !dispatch_policy::bkl_required<profile>(op)
            && static_cast<u32>(Bridge::argument<1>(frame)) == 129)
        {
            const auto address = static_cast<uptr>(Bridge::argument<0>(frame));
            return !(address % sizeof(u32)) && address <= hw::user_end - sizeof(u32)
                   && scalar.template operator()<F::futex>();
        }
#if defined(OK_STEP_SIGNALS)
        if (op == O::rt_sigprocmask && !dispatch_policy::bkl_required<profile>(op))
        {
            return scalar.template operator()<F::signal>();
        }
#endif
        checked_owner = false;
    }
    else if (slot.pid != pid || slot.tid != tid || !slot.process || !slot.thread)
    {
        return false;
    }
    // Path operations always need a capture. Skip the immediate I/O frame.
    if ((op == O::open || op == O::openat || op == O::newfstatat || op == O::stat || op == O::statx)
        && slot.process->resources().personality == Personality::linux)
    {
#ifdef OK_SERVICE_POINT
        OK_SERVICE_POINT(paths);
#endif
        return false;
    }
    return repeat_other(trap, last_trap, op);
}

[[gnu::noinline]] bool runtime_detail::RepeatContext::repeat_other(
    const hw::Trap& trap,
    u64& last_trap,
    lu::Operation op
)
{
    constexpr auto profile = lu::configured_native_profile();
    using O = lu::Operation;
    using S = smp::FreeSyscall;
    auto* direct_budget = budgets[cpu];
    const auto& process = *slot.process;
    auto& thread = *slot.thread;
    const bool linux = process.resources().personality == Personality::linux;
    S name = S::count;
    using F = smp::KernelFamily;
    F family = F::identity;
    uptr output{};
    i32 fd{};
    usize size{};
    bool wide{}, mismatch{};
    u32 wake_mask = ~u32{0};
    lu::TcpCall socket{};
    bool signal_frame{};
#if defined(OK_STEP_SIGNALS) && defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
    O signal_op{};
#endif
    if (linux)
    {
        using Bridge = lu::NativeBridge<profile>;
        const auto number = Bridge::syscall_number(frame);

        if (dispatch_policy::bkl_dispatch_forced)
        {
            return false;
        }
#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
        if (trap.kind == hw::TrapKind::page_fault)
        {
            family = F::cow_fault;
        }
        else if ((op == O::mmap || op == O::munmap || op == O::mprotect) && !dispatch_policy::bkl_required<profile>(op))
        {
            family = F::mm;
        }
        else
#endif
            if (op == O::count && profile != lu::Profile::mips
                && (number == lu::tcp_sendto_numbers[static_cast<usize>(profile)]
                    || number == lu::tcp_recvfrom_numbers[static_cast<usize>(profile)]))
        {
            socket = lu::tcp_call<profile>(static_cast<u32>(number));
            family = F::net;
        }
        else if (dispatch_policy::bkl_required<profile>(op) && !ImmediatePoll::epoll_number(number))
        {
            return false;
        }
        else if (op == O::getpid || op == O::gettid)
        {
            name = op == O::getpid ? S::getpid : S::gettid;
        }
#if defined(OK_STEP_SIGNALS)
        else if (op == O::rt_sigprocmask)
        {
            family = F::signal;
        }
#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
        else if (op == O::rt_sigreturn || (op == O::kill && static_cast<u32>(Bridge::argument<0>(frame)) == pid))
        {
            signal_frame = true;
            signal_op = op;
            family = F::signal;
        }
#endif
#endif
        else if (dispatch_policy::linux_family(op) == F::poll || ImmediatePoll::epoll_number(number))
        {
            family = F::poll;
        }
        else if (op == O::close)
        {
            fd = static_cast<i32>(Bridge::argument<0>(frame));
            family = F::fd;
        }
        else if (op == O::pread64 || op == O::pwrite64 || op == O::fsync || op == O::fdatasync)
        {
            name = op == O::pread64    ? S::pread64
                   : op == O::pwrite64 ? S::pwrite64
                   : op == O::fsync    ? S::fsync
                                       : S::fdatasync;
            family = F::file_io;
        }
        else if (op == O::read || op == O::write)
        {
            name = op == O::read ? S::read : S::write;
            family = F::pipe;
            fd = static_cast<i32>(Bridge::argument<0>(frame));
            output = static_cast<uptr>(Bridge::argument<1>(frame));
            size = static_cast<usize>(Bridge::argument<2>(frame));
        }
        else if (op == O::clock_gettime || op == O::clock_gettime32 || op == O::clock_gettime64)
        {
            if (static_cast<u32>(Bridge::argument<0>(frame)) != 1)
            {
                return false;
            }
            output = static_cast<uptr>(Bridge::argument<1>(frame));
            wide = op == O::clock_gettime64;
            name = S::clock_gettime;
            family = F::clock;
        }
        else if (op == O::futex || op == O::futex_time64)
        {
            const auto address = static_cast<uptr>(Bridge::argument<0>(frame));
            const auto command = static_cast<u32>(Bridge::argument<1>(frame));
            if (address % sizeof(u32) || address > hw::user_end - sizeof(u32))
            {
                return false;
            }
            if (command == 129 || command == 138)
            {
                if (command == 138)
                {
                    // O32 needs a checked stack copy in ordinary dispatch.
                    const auto call = Bridge::decode_call(frame, 6);
                    if (!call || !(wake_mask = static_cast<u32>(call.value().arguments[5])))
                    {
                        return false;
                    }
                }
                output = address;
            }
            else if (command == 128)
            {
                // Timeout errors precede EAGAIN. Leave contended timed waits to the bucket path.
                const auto timeout = static_cast<uptr>(Bridge::argument<3>(frame));
                if (timeout
                    && (!process.sole_caller()
                        || !resident_futex_timeout<profile>(process.resources().native_space, timeout, op)))
                {
                    return false;
                }
                if (!lease.pool || lease.slot >= futex_waits.size()
                    || futex_waits[lease.slot].pid.load(std::memory_order_acquire))
                {
                    return false;
                }
                const auto read = uaccess::with_user_word(
                    process.resources().native_space,
                    address,
                    uaccess::WordAccess::read,
                    [&](u32& word)
                    {
                        mismatch = futex_word_order(
                                       FutexWordAccess<futex_word_hardware_atomic>::load(&word),
                                       lu::Codec<profile>::profile.big_endian
                                   )
                                   != static_cast<u32>(Bridge::argument<2>(frame));
                    }
                );
                if (read != uaccess::WordResult::done || !mismatch)
                {
                    return false;
                }
            }
            else
            {
                return false;
            }
            family = F::futex;
        }
        else
        {
            return false;
        }
    }
    else
    {
        const auto call = hw::syscall(frame);
        const auto n = static_cast<syscall::Number>(call.number);
        if (process.resources().personality != Personality::native || dispatch_policy::native_bkl_required(call.number))
        {
            return false;
        }
        if (n == syscall::Number::clock_gettime && call.arguments[0] == 1)
        {
            name = S::clock_gettime;
            family = F::clock;
            output = call.arguments[1];
        }
        else if (n == syscall::Number::poll)
        {
            family = F::poll;
        }
        else if (n == syscall::Number::close)
        {
            fd = static_cast<i32>(call.arguments[0]);
            family = F::fd;
        }
        else if (n == syscall::Number::read || n == syscall::Number::write)
        {
            name = n == syscall::Number::read ? S::read : S::write;
            family = F::pipe;
            fd = static_cast<i32>(call.arguments[0]);
            output = call.arguments[1];
            size = call.arguments[2];
        }
        else if (dispatch_policy::native_family(call.number) == F::identity)
        {
            name = n == syscall::Number::getpid ? S::getpid : S::gettid;
        }
        else
        {
            return false;
        }
    }
    if (family == F::poll && !cpu && display_service_due())
    {
        // Service the seat after dispatch, outside the live backend view.
        return false;
    }
    if (!checked_io
        && (family == F::file_io || family == F::pipe || family == F::poll || family == F::fd || family == F::net
            || family == F::mm || family == F::cow_fault))
    {
        // Only this caller can create a sibling or install a continuation.
        // Both require leaving this backend invocation.
#ifdef OK_NET_POINT
        OK_NET_POINT(owner_checks, 1);
#endif
        if (!process.sole_caller() || owns_call_state(process, thread))
        {
            return false;
        }
        checked_io = true;
    }
    constexpr usize small = 64;
    u16 pipe = sched::invalid_description;
    u16 description = sched::invalid_description;
    if (family == F::pipe)
    {
        if (!size || size > sched::pipe_capacity || !uaccess::user_bounds(output, size))
        {
            return false;
        }
        // With no sibling the fd cannot close during the pinned turn.
        auto pin = kernel.scheduler().pin_descriptor(slot.process->resources(), fd, false);
        if (linux && size == sizeof(u64) && pin && pin->desktop.kind == sched::DesktopKind::eventfd && pin->readable
            && pin->writable && !pin->module_file && !pin->node && pin->pipe == sched::invalid_description
            && !pin->native_tcp_handle && !pin->native_udp_handle && !pin->unix_endpoint && !pin->unix_datagram
            && !pin->pty_endpoint && !pin->console && !pin->input_console && !pin->native_shared_file
            && pin->control.kind == fs::ControlNodeKind::none
            && lu::NativeBridge<profile>::argument<0>(frame) < sched::max_process_fds)
        {
            description = pin.id();
            family = F::fd;
        }
        else if (size <= small && linux && pin && pin->native_tcp_handle)
        {
            description = pin.id();
            socket = name == S::write ? lu::TcpCall::write : lu::TcpCall::read;
            family = F::net;
        }
        else if (
            !pin || pin->pipe == sched::invalid_description || pin->native_tcp_handle || pin->unix_endpoint
            || pin->unix_datagram || pin->pty_endpoint || pin->module_file || locked_device(*pin.get())
            || !(name == S::write ? pin->writable : pin->readable)
        )
        {
            return false;
        }
        else if (pin->unix_write_pipe != sched::invalid_description)
        {
            if (!linux || !pin->readable || !pin->writable || pin->pipe == pin->unix_write_pipe || !owns_image()
                || process.departed())
            {
                return false;
            }
            family = F::unix_socket;
            pipe = name == S::write ? pin->unix_write_pipe : pin->pipe;
        }
        else
        {
            pipe = pin->pipe;
        }
    }
    // Validate intermediate hardware observations on the backend copy. Only
    // the last trap can authorize delivery against the canonical frame.
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    const auto observed = hw::mips_o32_private::observation(frame);
    if (!observed.matches(frame) || observed.kind() != hw::mips_o32_private::CaptureKind::syscall_normalized)
    {
        return false;
    }
#elif defined(OK_PRIVATE_MIPS64_N64_SIGNAL)
    const auto observed = private_n64_backend::observation(frame);
    if (!observed.from(private_n64_backend::capability())
        || observed.kind() != private_n64_backend::CaptureKind::syscall_normalized
        || !observed.valid_for(frame, process.resources().native_space, view))
    {
        return false;
    }
#elif defined(OK_PRIVATE_PPC32_SIGNAL)
    if (linux)
    {
        const auto observed = private_ppc_backend::observation(frame);
        if (!observed.from(private_ppc_backend::capability())
            || !observed.valid_for(frame, process.resources().native_space, view))
        {
            return false;
        }
    }
#endif
    // A failed immediate attempt leaves the canonical frame untouched.
    if (!runtime_failure || !started || process.pid() != pid || thread.owner != pid || thread.tid != tid
        || thread.entry_stack != lease || !thread.native_active || thread.syscall_pending
        || thread.state != sched::ProcessState::running || thread.slot_state != sched::ThreadSlotState::live
        || !entry_stacks.can_repeat(
            lease,
            {pid, tid},
            cpu,
            view,
            trap.kernel_stack_pointer,
            thread.kernel_stack_top,
            &direct_budget->edges
        ))
    {
        direct_budget->entries = ReturnBudget::max_entries;
        return false;
    }
#if defined(OK_STEP_SIGNALS)
    if (family == F::signal && !signal_frame)
    {
        // A serving wait could clobber a resident user FP bank.
        if (!signal_gate.try_enter())
        {
            return false;
        }
        const bool done = repeat_mask(*direct_budget, kernel, process, thread, frame);
        signal_gate.leave();
        if (!done)
        {
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
    }
    else
#endif
        if (!direct_budget->available(kernel, process, thread, true))
    {
        // The outer dispatcher must not retry admission after a failed check.
        direct_budget->entries = ReturnBudget::max_entries;
        return false;
    }
    u64 value = name == S::getpid ? pid : name == S::gettid ? tid : 0;
#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
    if (family == F::mm || family == F::cow_fault)
    {
        if (!owns_image() || process.departed() || smp::return_work[cpu].pending())
        {
            --direct_budget->entries;
            return false;
        }
        spill();
        if (family == F::cow_fault)
        {
            if (!repeat_private_fault(trap))
            {
                --direct_budget->entries;
                return false;
            }
            if (!runtime_failure || smp::return_work[cpu].pending())
            {
                direct_budget->handled_fault = true;
                return false;
            }
            last_trap = direct_budget->sample;
            count_entry(&EntryCpu::faults);
            smp::count_syscall_family(family, true, false, false);
        }
        else
        {
            const auto result = repeat_mapping(op);
            if (!result)
            {
                --direct_budget->entries;
                return false;
            }
            if (*result < 0 || !runtime_failure || smp::return_work[cpu].pending()
                || !linux_bootstrap::complete<profile>(frame, *result))
            {
                direct_budget->committed = *result;
                direct_budget->committed_family = family;
                direct_budget->entries = ReturnBudget::max_entries;
                return false;
            }
        }
        // A subsequent fault must compare with the generation it entered.
        direct_budget->translations = process.resources().mm.translation_sequence.load(std::memory_order_acquire);
        return family == F::cow_fault || finished_repeat(direct_budget, cpu, last_trap, family, name);
    }
#endif
    if (family == F::futex && !mismatch)
    {
        if (!process.sole_caller())
        {
            if (!owns_image() || process.departed())
            {
                --direct_budget->entries;
                return false;
            }
            // Private keys need only the pinned pid and the checked address.
            spill();
            const FutexWait::Key key{.pid = pid, .address = output};
            value =
                wake_futex_key(kernel, key, static_cast<u32>(lu::NativeBridge<profile>::argument<2>(frame)), wake_mask);
            const bool reply =
                futex_handoffs[cpu].give_way(kernel.scheduler(), *direct_budget, pid, tid, output, value);
            if (smp::return_work[cpu].pending() || reply)
            {
                direct_budget->committed = static_cast<i64>(value);
                direct_budget->committed_family = family;
                direct_budget->entries = ReturnBudget::max_entries;
                return false;
            }
        }
        else if (!empty_wake(pid, output))
        {
            --direct_budget->entries;
            return false;
        }
    }
#if defined(OK_STEP_SIGNALS) && defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
    if (signal_frame)
    {
        spill();
        const SignalHold signals;
        const auto ready = repeat_signal_frame(signal_op);
        if (!ready)
        {
            --direct_budget->entries;
            return false;
        }
        if (!*ready)
        {
            // A failed handler copy has already committed the fatal signal.
            direct_budget->committed = 0;
            direct_budget->committed_family = family;
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
#ifdef OK_NET_POINT
        OK_NET_POINT(signal_frames, 1);
#endif
    }
#endif
    if (family == F::net || family == F::file_io)
    {
        spill();
        const auto moved = family == F::net ? repeat_socket(socket, description)
                           : owns_image() && !process.departed() && !smp::return_work[cpu].pending()
                               ? repeat_file(kernel, *slot.process, thread, frame, name, *direct_budget)
                               : std::optional<i64>{};
        if (!moved)
        {
            --direct_budget->entries;
            return false;
        }
        // A parked write is accounted when its checkpoint completes.
        if (!direct_budget->file_pending)
        {
            complete_io(thread, io_call(op), *moved);
        }
        if (direct_budget->file_pending || *moved < 0 || smp::return_work[cpu].pending())
        {
            direct_budget->committed = *moved;
            direct_budget->committed_family = family;
            direct_budget->transfer = name;
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
        value = static_cast<u64>(*moved);
    }
    if (family == F::fd && (name == S::read || name == S::write))
    {
        auto* lock = direct_budget->step_lock;
        if (!lock || lock->held() || !owns_image() || process.departed() || thread.module_read)
        {
            --direct_budget->entries;
            return false;
        }
        spill();
        if (!lock->try_take())
        {
            --direct_budget->entries;
            return false;
        }
        std::optional<i64> moved;
        if (!lock->take_for(pid) && !smp::return_work[cpu].pending())
        {
            moved = try_counter(*this, fd, description, output, name == S::write);
        }
        lock->release();
        if (!moved)
        {
            --direct_budget->entries;
            return false;
        }
        complete_io(thread, io_call(op), *moved);
        if (*moved < 0 || smp::return_work[cpu].pending() || !linux_bootstrap::complete<profile>(frame, *moved))
        {
            direct_budget->committed = *moved;
            direct_budget->committed_family = family;
            direct_budget->committed_locked = true;
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
        last_trap = direct_budget->sample;
        smp::detail::owner_add(entry_cpus[cpu].syscalls);
        smp::count_syscall_family(family, false, true);
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(admitted);
#endif
        return true;
    }
    if (family == F::poll || family == F::fd)
    {
        if (family == F::poll)
        {
            ImmediatePoll poll{kernel, slot.process->resources(), this};
            const auto result = poll.run(frame);
            if (!result)
            {
                --direct_budget->entries;
                return false;
            }
            value = *result;
            poll.finish();
        }
        else
        {
            const auto closed = kernel.scheduler().try_close_descriptor(slot.process->resources(), fd, true, linux);
            if (!closed)
            {
                --direct_budget->entries;
                return false;
            }
            if (!*closed)
            {
                direct_budget->committed = error(*closed);
            }
        }
        if (direct_budget->committed || smp::return_work[cpu].pending())
        {
            direct_budget->committed = direct_budget->committed.value_or(static_cast<i64>(value));
            direct_budget->committed_family = family;
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
    }
    if (family == F::pipe || family == F::unix_socket)
    {
        auto& scheduler = kernel.scheduler();
        const bool writing = name == S::write;
        // The sole thread owns the fd. Recovery, waits and SIGPIPE must go
        // through the observers before committing anything.
        // Keep the large buffer off the entry stack. A busy pool hands
        // the untouched call to normal capture.
        std::array<std::byte, small> local;
        TransferLease lease;
        auto buffer = size <= small ? std::span<std::byte>{local} : lease.acquire();
        if (buffer.empty())
        {
            --direct_budget->entries;
            return false;
        }
        const auto& space = process.resources().native_space;
        if (writing ? !hw::copy_from_user(space, buffer.data(), output, size)
                    : !hw::user_range(space, output, size, true))
        {
            --direct_budget->entries;
            return false;
        }
        const auto bytes = std::span<std::byte>{buffer.data(), size};
        // Try a whole fragment only. Dispatch owns partial stream writes and waits.
        const bool stream = family == F::unix_socket;
        const auto sender = stream && writing
                                ? sched::UnixPeerCredentials{pid, process.credentials().uid, process.credentials().gid}
                                : sched::UnixPeerCredentials{};
        const auto moved = writing  ? scheduler.write_pipe_fragment(pipe, bytes, true, sender)
                           : stream ? scheduler.try_read_stream_bytes(pipe, bytes)
                                    : scheduler.read_pipe(pipe, bytes, true);
        if (!moved)
        {
            --direct_budget->entries;
            return false;
        }
        value = moved.value();
        bool failed = !writing && value && !hw::copy_to_user(space, output, buffer.data(), value);
        if (failed)
        {
            // CPU 0 can age the page after the range check, and the bytes have
            // left the pipe: only a recovering copy still delivers them.
            spill();
            failed = !uaccess::copy_to_user(space, output, buffer.data(), value);
        }
        thread.io.complete(writing, failed ? -14 : static_cast<i64>(value));
        // A wake can post work on this CPU. Settle the result exactly once,
        // even if a freeze races the wake.
        if (failed || smp::return_work[cpu].pending())
        {
            direct_budget->committed = failed ? i64{-14} : static_cast<i64>(value);
            direct_budget->committed_family = family;
            direct_budget->transfer = name;
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
    }
    if (family == F::clock && !linux)
    {
        const auto now = direct_budget->sample;
        const posix::ClockTime result{static_cast<i64>(now / 1000000000), static_cast<i64>(now % 1000000000)};
        if (!hw::copy_to_user(process.resources().native_space, output, &result, sizeof(result)))
        {
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
    }
    if (family == F::clock && linux && !repeat_clock(process, output, wide, direct_budget->sample))
    {
        direct_budget->entries = ReturnBudget::max_entries;
        return false;
    }
    if (linux)
    {
        if (!signal_frame
            && !(
                mismatch ? linux_bootstrap::complete<profile>(frame, -11)
                         : lu::NativeBridge<profile>::encode_return(frame, {value, 0})
            ))
        {
            if (family == F::file_io || family == F::pipe || family == F::unix_socket
                || (family == F::futex && !mismatch) || family == F::poll || family == F::fd || family == F::net)
            {
                direct_budget->committed_family = family;
                direct_budget->committed = static_cast<i64>(value);
                direct_budget->transfer = name;
            }
            direct_budget->entries = ReturnBudget::max_entries;
            return false;
        }
    }
    else
    {
        hw::set_return_value(frame, static_cast<i64>(value));
    }
#if !defined(OK_ENABLE_TEST_POINTS) && !defined(OK_PRIVATE_MIPS_O32_SIGNAL) && !defined(OK_PRIVATE_MIPS64_N64_SIGNAL)  \
    && !defined(OK_PRIVATE_PPC32_SIGNAL)
    // The sole pinned caller cannot change identity, ABI or lease on a
    // scalar return. Drop this proof before any other dispatch.
    checked_owner = linux
                    && (family == F::identity || family == F::clock || (family == F::signal && !signal_frame)
                        || (family == F::futex && !mismatch))
                    && process.sole_caller();
#endif
    return finished_repeat(direct_budget, cpu, last_trap, family, name);
}

#if defined(OK_KERNEL_FREESTANDING)
bool wait_for_module_event(interrupt::EventSequence& progress, usize expected, u64 deadline)
{
    const auto wait = [&](u64 target) { return interrupt::wait_for_event(progress, expected, target); };
    if (!runtime_kernel || !started || shutdown_admission_closed || native_shutdown_pending())
    {
        return wait(deadline);
    }
    auto& kernel = *runtime_kernel;
    const auto review = []
    {
#if defined(OK_STEP_SIGNALS)
        // A sleeping caller consumes no user CPU timer budget.
        return private_timer_review_pending(false);
#else
        return false;
#endif
    };
    const auto service = [&]
    {
        // A teardown holding either gate can itself be waiting for this module.
        StepLock lock;
        const bool owned = signal_gate.owned_by_current_cpu();
        std::optional<HousekeepingTurn> turn;
        if (!owned || lock.held())
        {
            turn.emplace(lock, false);
        }
        if (!owned && !signal_gate.try_enter())
        {
            return;
        }
        if (turn && *turn)
        {
            sched::idle_window.reviewing_clock();
            static_cast<void>(service_deadlines(kernel));
        }
        else if (!display_service_due())
        {
            if (const auto now = arch::monotonic_nanoseconds())
            {
                kernel.scheduler().expire_wait_deadlines(now.value());
            }
        }
        if (!owned)
        {
            signal_gate.leave();
        }
    };
    return wait_with_deadlines(kernel.scheduler(), deadline, arch::monotonic_nanoseconds, review, service, wait);
}
#endif

// The last step found nothing, and nothing was queued here since: CPU 0's
// loop may complete waits between its step and its idle wait.
bool idle()
{
    const auto cpu = smp::current_cpu();
#if defined(OK_STEP_SIGNALS)
    if (private_timer_review_pending())
    {
        return false;
    }
#endif
    // A held display lease does not count: the halt limit paces its service.
    if (!runtime_kernel || smp::return_work[cpu].pending() || runtime_kernel->scheduler().job_work_pending())
    {
        return false;
    }
    {
        const net::ServiceScope net;
        if (udp_work_pending(*runtime_kernel))
        {
            return false;
        }
    }
    return runtime_kernel->scheduler().cpu_idle(cpu) && runtime_kernel->scheduler().run_queue(cpu).empty()
           && idle_before_deadline(runtime_kernel->scheduler().earliest_deadline(), arch::monotonic_nanoseconds);
}

// Ends a process whose file mapping refused an access.
static void finish_file_fault(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    sched::ProcessId pid,
    ModuleFaultResult fault
)
{
    emit("OK_NATIVE scope=hardware fault=contained\n");
    const auto& numbering = private_job_numbering(process.resources().personality);
    finish(kernel, pid, 0, fault == ModuleFaultResult::bus_error ? job::translate(job::generic, numbering, 7) : 11);
}

#ifdef OK_TIMER_SIGNAL_MODEL
void (*before_signal_delivery)(Kernel&, sched::ThreadControlBlock&){};
#endif

// One pass of the native runtime on this CPU (spec 1): housekeeping when due,
// then the next thread from the run queues: its resume, its user entry, its
// trap and its syscall, then put_prev. It runs without the big kernel lock
// and takes it only where StepLock says.
// The public single-step API still yields at the first trap.
bool step(Kernel& kernel)
{
    return run_step(kernel, false);
}

bool runtime_detail::run_step(Kernel& kernel, bool direct)
{
    const auto cpu = smp::current_cpu();
    direct = direct && !dispatch_policy::bkl_dispatch_forced;
    if (cpu == 0)
    {
        smp::return_work[cpu].begin();
    }
    if (runtime_kernel != nullptr)
    {
        runtime_kernel->scheduler().leave_idle(cpu);
    }
    if (shutdown_admission_closed || native_shutdown_pending())
    {
        return false;
    }
    if (runtime_step_active[cpu])
    {
        fail_runtime(Status::busy("native step is not reentrant"));
        return false;
    }
    // Active first, then the shutdown check again (spec 1.4): the shutdown
    // wait closes steps before it scans the active flags (wait_other_steps),
    // so a step it does not see active sees the close here.
    RuntimeStepGuard step_guard;
    if (steps_closed.load(std::memory_order_seq_cst) || shutdown_admission_closed || native_shutdown_pending())
    {
        return false;
    }
    sched::ReapBatch reaps;
    StepLock lock;
#ifdef OK_KERNEL_FREESTANDING
    if (auto status = require_cpu_service_stack(); !status)
    {
        fail_runtime(status);
        return false;
    }
#endif
    if (!runtime_failure)
    {
        started = false;
        return false;
    }
    // A thread a caller left on this CPU parks with the owner check too (the
    // step itself always leaves its CPU empty).
    if (kernel.scheduler().cpu_slot(cpu).occupied())
    {
        lock.take();
        settle_park(kernel, lock, cpu);
        if (!kernel.posix().activate(0))
        {
            return false;
        }
    }
    if (!started)
    {
        return false;
    }
    auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        fail_runtime(now.status());
        emit("OK_TEST_FAIL native-clock=unavailable\n");
        return false;
    }
    // Poll after IRQ service, before expiring retries or choosing idle.
    file_io::poll_storage(kernel.scheduler());
    if (!housekeeping(kernel, lock, cpu, now.value()))
    {
        return false;
    }
    ReturnBudget budget{now.value(), kernel.scheduler().earliest_deadline(), cpu};
    budget.step_lock = &lock;
    bool waiting_deadline =
        budget.deadline != sched::DeadlineHeap<sched::deadline_keys>::never || (cpu == 0 && display_service_due());
    constexpr u64 slice = sched::fair_granule_ns;
    if (budget.deadline > budget.start && budget.deadline - budget.start > slice)
    {
        budget.deadline = budget.start + slice;
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (lock.held())
    {
        waiting_deadline |= private_signal_wait_pending(kernel);
    }
#endif
    // Selection is lock-free of the kernel lock (spec 4.2): the run queues on
    // every profile; threads are queued by the transitions that make them
    // runnable, and each CPU takes the next one from its own queue or steals
    // one. UP profiles and -smp 1 use queue 0.
    lock.release();
    if (cpu == 0 && mapped_files_pending())
    {
        // The forced-lock arm entered the step with its caller's hold.
        if (lock.caller_held())
        {
            smp::bkl_unlock();
        }
        drain_mapped_files();
        if (lock.caller_held())
        {
            ServingAcquire::take();
            smp::bkl_mark_work();
        }
    }
    if (!runtime_failure || !started)
    {
        started = false;
        return false;
    }
    // A secondary may have skipped housekeeping or lost the drain to CPU 0.
    if (sched::terminal_outbox_pending.load(std::memory_order_acquire))
    {
        lock.take();
        tty_drain_outbox(kernel);
        lock.release();
    }
    signal_return[cpu].store(false, std::memory_order_release);
    auto picked = kernel.scheduler().pick(cpu);
    // The idle handshake: after enter_idle publishes this CPU idle, a push to
    // its queue wakes it; work already queued is taken first.
    for (usize retry = 0; !picked && retry < 2; ++retry)
    {
        const auto check = kernel.scheduler().enter_idle(cpu);
        if (check == sched::SchedulerState::IdleCheck::halt)
        {
            return waiting_deadline || kernel.scheduler().job_work_pending();
        }
        picked = kernel.scheduler().pick(cpu);
        // Another queue's entries only hint at a steal: without one this CPU
        // halts with its flag still published.
        if (!picked && check == sched::SchedulerState::IdleCheck::steal_hint)
        {
            return waiting_deadline || kernel.scheduler().job_work_pending();
        }
    }
    if (!picked)
    {
        return true;
    }
    kernel.scheduler().leave_idle(cpu);
    // A step admitted before COMMIT can steal the requeued init leader.
    if (native_shutdown_pending())
    {
        kernel.scheduler().put_prev(cpu);
        return false;
    }
    const Candidate chosen = picked->ref;
    // The CPU-slot pin keeps the picked process and thread (spec 3.2 (b)).
    auto* process = kernel.scheduler().cpu_slot(cpu).process;
    auto* running = kernel.scheduler().cpu_slot(cpu).thread;
    if (!process || !running || running->tid != chosen.tid)
    {
        fail_runtime(Status::fault("picked thread lost its CPU slot"));
        return false;
    }
    RetainedEntry retained{running->entry_stack, {chosen.pid, chosen.tid}, cpu};
#if defined(OK_STEP_SIGNALS)
    const auto timer_slot = process->process_slot();
    private_timer_selected(kernel, *process, now.value());
    if (private_jobctl_owed(timer_slot))
    {
        lock.take();
        private_jobctl_retry(kernel, *process);
    }
#endif
    const auto put_prev = [&]
    {
        retained.end();
        static_cast<void>(kernel.posix().activate(0));
#if defined(OK_STEP_SIGNALS)
        if (private_timer_armed(timer_slot))
        {
            if (cpu && !signal_gate.owned_by_current_cpu())
            {
                static_cast<void>(lock.try_take());
            }
            private_timer_accounted(timer_slot, chosen.pid);
        }
#endif
    };
    if (resume_needs_lock(kernel, *picked, *process, *running) && lock.take_for(chosen.pid))
    {
        // Frozen since the pick: its group's transition takes it as it is.
        smp::detail::owner_add(smp::evidence_cpus[cpu].frozen_skips);
        put_prev();
        return runtime_failure.ok();
    }
#if defined(OK_STEP_SIGNALS)
    if (!lock.held() && running->syscall_pending
        && (picked->probed || private_signal_maybe_pending(kernel, *process, *running)))
    {
        const auto call = pipe_continuation(*running);
        if (call.object.pool)
        {
            const auto resumed = private_resume_pipe_signal(kernel, *process, *running, call.writing, picked->probed);
            if (resumed == PipeSignalResume::stay || (resumed == PipeSignalResume::locked && lock.take_for(chosen.pid)))
            {
                put_prev();
                return runtime_failure.ok();
            }
        }
    }
#endif
    // The delivery point (spec 4.8): a pending exit (a kill, a fatal
    // decision) is applied by this thread of the group before anything
    // resumes; its lease is inactive and it holds no lock but the kernel's.
    // An exit requested after the check above is applied at the next pick:
    // the requester kicked this CPU.
    if (lock.held() && deliver_pending_exit(kernel, chosen.pid))
    {
        put_prev();
        return runtime_failure.ok();
    }
    std::optional<SignalHold> resume_signals;
    if (lock.held())
    {
        // A ready result or output fault takes precedence over interruption.
        if (picked->probed)
        {
            if (const auto object = thread_wait_object(child_waits, *running); object.pool)
            {
                auto wait = child_wait_objects.resolve(object);
                if (wait && child_wait_probe(kernel, chosen.pid, wait.value()->operation) != -11)
                {
                    static_cast<void>(
                        kernel.scheduler().complete_wait(wait.value()->ticket, sched::WaitCompletion::ready)
                    );
                }
            }
            else
            {
                audit_probed_poll(kernel, chosen);
            }
        }
        resume_signals.emplace();
        if (const auto settled = resume_interrupted_wait(kernel, chosen, now.value(), picked->probed);
            settled != InterruptedWait::proceed)
        {
            put_prev();
            return settled == InterruptedWait::stay ? runtime_failure.ok() : false;
        }
        // Keep a committed interruption and its delivery under one hold.
        // Unfinished calls may still need to poll a module without the gate.
        if (running->syscall_pending)
        {
            resume_signals.reset();
        }
    }
#ifdef OK_TIMER_SIGNAL_MODEL
    if (before_signal_delivery)
    {
        before_signal_delivery(kernel, *running);
    }
#endif
    // Owner unlink (spec 4.3): what a finished wait left on its channels goes.
    kernel.scheduler().settle_wait_links(cpu);
    // A probed thread runs only once its resume completed the wait.
    if (!kernel.scheduler().resume_current(cpu))
    {
        put_prev();
        return true;
    }
#ifdef OK_PRIVATE_POLL_MASK
    // A signal owed to this process may be taken now that a wait has ended,
    // but only CPU 0 retries it and this step does not wake it.
    if (cpu && running->syscall_pending && owed_slots.test(process->process_slot()))
    {
        smp::return_work[0].post();
    }
#endif
    // Finish a captured transfer before any decoder or descriptor lookup.
    auto& file = file_io::requests[process->thread_index(*running)];
    if (file.caller.tid)
    {
        bool complete = true;
        const bool free = file.unlocked && !lock.caller_held();
        if (free)
        {
            lock.release();
        }
        const auto result = [&]
        {
            std::optional<smp::FreeSyscallScope> scope;
            if (free)
            {
                scope.emplace();
            }
            return file_io::resume(kernel, *process, *running, file, complete);
        }();
        if (complete)
        {
            const auto call =
                process->resources().personality == Personality::linux
                    ? io_call(Classified{lu::ConfiguredNativeBridge::syscall_number(running->native_frame)}.operation())
                    : io_call(static_cast<syscall::Number>(hw::syscall(running->native_frame).number));
            complete_io(*running, call, result);
            running->syscall_pending = false;
            running->console_wait_epoch = 0;
            if (auto status = set_result(*process, running->native_frame, result); !status)
            {
                lock.take();
                runtime_failure = status;
                finish(kernel, chosen.pid, 127);
            }
        }
        else if (!file.caller.tid || file.stream_wait != sched::ThreadWaitReason::none)
        {
            bind_descriptor_wait(kernel, *process, *running);
        }
        step_guard.file_slice = !complete && file.caller.tid;
        file_io::settle_stop(kernel, *process);
        settle_park(kernel, lock, cpu);
        put_prev();
        return runtime_failure.ok();
    }
    if (file_io::stops[process->process_slot()].load(std::memory_order_acquire))
    {
        file_io::settle_stop(kernel, *process);
        put_prev();
        return runtime_failure.ok();
    }
    if (lock.held() && linux_udp_receive_object(*running).pool && !running->syscall_pending)
    {
        static_cast<void>(
            linux_udp_receive_invariant(Status::fault("Linux UDP receive owner lost its pending syscall before entry"))
        );
        return false;
    }
    bool linux_udp_delay_slot = false;
    // A syscall trapped by this step's entry, not a continuation resumed.
    bool trapped_this_step = false;
    // A completed poll, futex WAIT or sleep produces its own result on its
    // owner's CPU (spec 4.4) before anything decodes its frame; a result lets the thread
    // enter user mode in this same step, a re-armed poll parks it again.
    bool owned_settled = false;
    if (running->native_active)
    {
        bool owned_complete = true;
        const auto owned = lock.held() ? resume_owned_wait(kernel, *process, *running, owned_complete)
                                       : resume_free_wait(kernel, *process, *running);
        if (owned)
        {
            owned_settled = true;
            if (owned_complete)
            {
                running->syscall_pending = false;
                running->console_wait_epoch = 0;
                if (auto status = set_result(*process, running->native_frame, *owned); !status.ok())
                {
                    lock.take();
                    runtime_failure = status;
                    finish(kernel, chosen.pid, 127);
                    put_prev();
                    started = false;
                    return false;
                }
            }
        }
    }
    // A poll that re-armed and was ready at arm_poll's own check completed its
    // new wait, which leaves this thread runnable: it runs on here, so it is
    // running again. One that stays armed is blocked, with its call pending.
    static_cast<void>(kernel.scheduler().resume_current(cpu));
    // A syscall the frozen check kept (spec 4.8) is dispatched as the trap it
    // was: never with a stored result, and with that trap's delay-slot
    // exclusion.
    bool deferred_trap = false, rejected_socket = false;
    if (running->syscall_deferred)
    {
        deferred_trap = running->syscall_pending && !owned_settled;
        if (deferred_trap)
        {
            linux_udp_delay_slot = running->syscall_delay_slot;
            rejected_socket = captured_socket(*running) && !syscall_origins.resume_deferred_socket(*process, *running);
        }
        running->syscall_deferred = false;
        running->syscall_delay_slot = false;
    }
user_entry:
#ifdef OK_RETURN_POINT
    OK_RETURN_POINT(resume);
#endif
    bool completed = false;
    bool queue_resume = false;
    budget.wait_return = false;
    if (!running->syscall_pending)
    {
        // Resolve an interrupted section before a signal can save its return PC.
        if (budget.entries == 1 && process->resources().personality == Personality::linux)
        {
            auto& registration = rseq::registrations[running->entry_stack.slot];
            if (registration.address
                && !registration.resume(process->resources().native_space, running->native_frame.pc, cpu))
            {
                resume_signals.reset();
                if (!lock.take_for(chosen.pid))
                {
                    finish(kernel, chosen.pid, 0, 11);
                }
                put_prev();
                return runtime_failure.ok();
            }
        }
        running->unix_connect = {};
        running->batch_installation = running->batch_deadline = running->batch_socket_deadline = 0;
        running->module_read = {};
#if defined(OK_STEP_SIGNALS)
        if (lock.held())
        {
            if (!resume_signals)
            {
                resume_signals.emplace();
            }
            if (!private_signal_deliver(kernel, *process, *running))
            {
                put_prev();
                return true;
            }
        }
#endif
        resume_signals.reset();
        if (running->tls.set_tid_address)
        {
            const uptr destination = running->tls.set_tid_address;
            running->tls.set_tid_address = 0;
            std::array<u8, 4> bytes{};
            constexpr bool big_endian = lu::Codec<lu::configured_native_profile()>::profile.big_endian;
            for (usize i = 0; i < bytes.size(); ++i)
            {
                bytes[i] = static_cast<u8>(running->tid >> (8 * (big_endian ? 3 - i : i)));
            }
            static_cast<void>(
                uaccess::copy_to_user(process->resources().native_space, destination, bytes.data(), bytes.size())
            );
        }
        // User code runs without the lock (enter_unlocked releases a lock the
        // caller holds, the smp_unlocked=n arm).
        lock.release();
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(owner);
#endif
        if (running->owner != chosen.pid || running->tid != chosen.tid)
        {
            runtime_failure = Status::denied("entry stack owner disagrees with selected thread");
            started = false;
            return false;
        }
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(lease);
#endif
        auto active =
            retained.held
                ? entry_stacks.continue_entry(running->entry_stack, retained.owner, cpu, running->kernel_stack_top)
                : entry_stacks.activate_entry(running->entry_stack, retained.owner, cpu, running->kernel_stack_top);
        if (!active)
        {
            runtime_failure = active.status();
            started = false;
            return false;
        }
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(abi);
#endif
        retained.held = false;
        const auto view = active.value();
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        if (!private_n64_begin(*process, *running, view))
        {
            static_cast<void>(entry_stacks.deactivate_entry(running->entry_stack, {chosen.pid, chosen.tid}, cpu));
            runtime_failure = Status::fault("private n64 entry readiness missing");
            started = false;
            return false;
        }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
        if (!private_mips_begin(*running))
        {
            static_cast<void>(entry_stacks.deactivate_entry(running->entry_stack, {chosen.pid, chosen.tid}, cpu));
            runtime_failure = Status::fault("private MIPS entry readiness missing");
            started = false;
            return false;
        }
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
        if (process->resources().personality == Personality::linux && !private_ppc_begin(*process, *running, view))
        {
            static_cast<void>(entry_stacks.deactivate_entry(running->entry_stack, {chosen.pid, chosen.tid}, cpu));
            runtime_failure = Status::fault("private PPC entry readiness missing");
            started = false;
            return false;
        }
#endif
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(translations);
#endif
        // Before the entry: a fault on a translation changed meanwhile resumes.
        budget.handled_fault = false;
        budget.translations = process->resources().vm().mm.translation_sequence.load(std::memory_order_acquire);
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(capture);
#endif
        if (direct)
        {
            budgets[cpu] = &budget;
        }
        auto trap = shared_capture.enter(
            syscall_origins,
            vfs_continuations,
            process,
            running,
            view,
            kernel.scheduler(),
            cpu,
            &budget.classified
        );
        if (direct)
        {
            budgets[cpu] = nullptr;
        }
        const auto translations = budget.translations;
        const auto capture = trap ? trap.value().kernel_stack_pointer : 0;
#if defined(OK_ENABLE_TEST_POINTS) || defined(OK_LOCK_DEBUG)
        const bool captured = capture != 0 && view.contains(capture);
#else
        // BackendCapture rejects every out-of-view or missing required SP.
        const bool captured = capture != 0;
#endif
        const bool needs_capture =
            trap
            && (trap.value().kind == hw::TrapKind::syscall || trap.value().kind == hw::TrapKind::timer
                || trap.value().kind == hw::TrapKind::interrupt);
        const bool bad_capture = ((capture || needs_capture) && !captured)
                                 || (budget.committed && (!captured || trap.value().kind != hw::TrapKind::syscall));
#if defined(OK_PRIVATE_MIPS64_N64_SIGNAL) || defined(OK_PRIVATE_MIPS_O32_SIGNAL)
        // A copy-on-write fault resumes the same frame. Its capture keeps the
        // handler readiness; without one the thread stays unverified.
        const bool resumable_fault =
            captured && (trap.value().kind == hw::TrapKind::page_fault || trap.value().kind == hw::TrapKind::exception);
        // The entry was turned back before user mode, for instance because the
        // turn ended during dispatch. A handler that comes due before the next
        // entry must still find the frame as it was.
        const bool turned_back =
            !trap && (trap.status().code() == StatusCode::would_block || trap.status().code() == StatusCode::not_found);
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        // The observation expires with view deactivation. Consume it first.
        const bool n64_capture_valid =
            !needs_capture || (!bad_capture && private_n64_capture(*process, *running, view));
        const bool n64_fault_captured = resumable_fault && private_n64_capture(*process, *running, view);
        if (turned_back)
        {
            private_n64_refuse(*process, *running);
        }
        else if ((!needs_capture && !n64_fault_captured) || !n64_capture_valid)
        {
            private_n64_revoke(*running);
        }
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
        const bool ppc_linux = process->resources().personality == Personality::linux;
        // A refused entry (the code this thread was preempted in is unmapped or
        // revoked) ran nothing, so it has no capture: the process ends below or
        // enters the same frame again.
        const bool ppc_capture_valid =
            !ppc_linux || !trap || (!bad_capture && private_ppc_capture(*process, *running, view));
        if (ppc_linux && !trap)
        {
            private_ppc_refuse(*running);
        }
        else if (!ppc_capture_valid)
        {
            private_ppc_revoke(*running);
        }
#endif
        // Dispatch can retain the activation, never the hardware view.
        const bool keep = direct && trap && !bad_capture && budget.entries < ReturnBudget::max_entries
                          && RestartAdapter<lu::configured_native_profile()>::syscall_trap(trap.value())
                          && retain_call(*process, running->native_frame, budget.classified);
        if (keep)
        {
            retained.held = entry_stacks.suspend_entry(running->entry_stack, retained.owner, cpu, view).ok();
        }
        const auto deactivated =
            retained.held ? Status{} : entry_stacks.deactivate_entry(running->entry_stack, retained.owner, cpu);
        if (!deactivated || bad_capture)
        {
            syscall_origins.revoke(*running);
            vfs_continuations.revoke(*running);
            runtime_failure = !deactivated ? deactivated : Status::fault("missing owned privileged capture");
            started = false;
            emit("OK_TEST_FAIL native-entry-stack=ownership\n");
            return false;
        }
#ifdef OK_PRIVATE_PPC32_SIGNAL
        // Other traps end in the process: a vector without a capture kind (an
        // alignment fault) is this program's fault, not the runtime's.
        if (!ppc_capture_valid && needs_capture)
        {
            syscall_origins.revoke(*running);
            vfs_continuations.revoke(*running);
            runtime_failure = Status::fault("private PPC capture readiness missing");
            started = false;
            return false;
        }
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        if (!n64_capture_valid)
        {
            syscall_origins.revoke(*running);
            vfs_continuations.revoke(*running);
            runtime_failure = Status::fault("private n64 capture readiness missing");
            started = false;
            return false;
        }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
        if (needs_capture)
        {
            if (!private_mips_capture(*running))
            {
                syscall_origins.revoke(*running);
                vfs_continuations.revoke(*running);
                runtime_failure = Status::fault("private MIPS capture readiness missing");
                started = false;
                return false;
            }
        }
        else if (turned_back)
        {
            private_mips_refuse(*running);
        }
        else if (!resumable_fault || !private_mips_capture(*running))
        {
            private_mips_revoke(*running);
        }
#endif
        if (captured)
        {
            if (trap.value().kind == hw::TrapKind::syscall)
            {
                count_entry(&EntryCpu::syscalls);
            }
            else if (trap.value().kind == hw::TrapKind::timer)
            {
                count_entry(&EntryCpu::timers);
            }
            else if (trap.value().kind == hw::TrapKind::interrupt)
            {
                count_entry(&EntryCpu::interrupts);
            }
            else
            {
                count_entry(&EntryCpu::faults);
            }
        }
        else
        {
            count_entry(&EntryCpu::rejections);
        }
        if (budget.committed)
        {
            smp::count_syscall_family(budget.committed_family, !budget.committed_locked, budget.committed_locked);
            if (budget.transfer != smp::FreeSyscall::count)
            {
                smp::count_free_syscall(budget.transfer);
            }
            if (budget.file_pending)
            {
                running->syscall_pending = true;
                step_guard.file_slice = true;
                bool complete = true;
                file_io::park_sync(kernel.scheduler(), file, complete);
                file_io::settle_stop(kernel, *process);
                settle_park(kernel, lock, cpu);
                put_prev();
                return runtime_failure.ok();
            }
            // Only UDP can commit an error in the local transport path. It is already target-numbered.
            const auto status = budget.committed_family == smp::KernelFamily::net && *budget.committed < 0
                                    ? set_linux_udp_result(*process, running->native_frame, *budget.committed)
                                    : set_result(*process, running->native_frame, *budget.committed);
            if (!status)
            {
                fail_runtime(status);
            }
            put_prev();
            return runtime_failure.ok();
        }
        // The frozen check (spec 4.8): a group transition froze this
        // thread's group while it ran user code. It skips trap handling and
        // dispatch; the frame keeps the trap (a trapped syscall stays
        // pending, a fault is taken again) and put_prev takes it off the CPU.
        if (trap && smp::bkl_thread_frozen(chosen.pid))
        {
            smp::detail::owner_add(smp::evidence_cpus[cpu].frozen_skips);
            if (trap.value().kind == hw::TrapKind::syscall)
            {
                running->syscall_pending = true;
                running->syscall_deferred = true;
                running->syscall_delay_slot =
                    linux_udp_delay_slot_excluded<lu::configured_native_profile()>(trap.value());
            }
            else if (trap.value().kind == hw::TrapKind::timer)
            {
                ++running->cpu_time_ticks;
            }
            put_prev();
            return runtime_failure.ok();
        }
        // A sibling replaced the address space before this entry reached user
        // mode (counted as a rejected entry and in OK_SMP_MM retiring_rejects):
        // nothing ran, and the thread enters the current space at its next
        // dispatch, as after a preemption.
        if (!trap && trap.status().code() == StatusCode::would_block)
        {
        }
        else if (!trap)
        {
            // The code went away while the thread was preempted: the refusal
            // stands for the fault its fetch would take, as in Linux. A page
            // that came back, here or on another CPU since the entry began, is
            // entered at the next dispatch.
            auto& resources = process->resources();
            const uptr pc = running->native_frame.pc;
            const auto fault =
                executable_address(resources, pc) ? resolve_shm_fault(resources, pc) : ModuleFaultResult::segmentation;
            if (fault == ModuleFaultResult::resolved
                || (fault == ModuleFaultResult::none && trap.status().code() == StatusCode::not_found
                    && resources.vm().mm.translation_sequence.load(std::memory_order_acquire) != translations))
            {
            }
            else if (fault != ModuleFaultResult::none)
            {
                lock.take();
                finish_file_fault(kernel, *process, chosen.pid, fault);
            }
            else
            {
                lock.take();
                finish(kernel, chosen.pid, 127);
                emit("OK_NATIVE scope=hardware enter=failed reason=");
                emit(trap.status().message());
                emit("\n");
            }
        }
        else if (trap.value().kind == hw::TrapKind::syscall)
        {
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_PRIVATE_FUTEX_PEER_FIXTURE)
            if (auto status = record_peer_trap(kernel, chosen.pid, chosen.tid, running->native_frame); !status)
            {
                runtime_failure = status;
                started = false;
                return false;
            }
#endif
            linux_udp_delay_slot = linux_udp_delay_slot_excluded<lu::configured_native_profile()>(trap.value());
            running->syscall_pending = true;
            running->syscall_deferred = false;
            trapped_this_step = true;
        }
        else if (trap.value().kind == hw::TrapKind::interrupt)
        {
            if (!interrupt_reported.exchange(true, std::memory_order_relaxed))
            {
                emit_line("OK_NATIVE scope=hardware interrupt=preempted\n");
            }
        }
        else if (trap.value().kind == hw::TrapKind::timer)
        {
            ++running->cpu_time_ticks;
            if (!timer_reported.exchange(true, std::memory_order_relaxed))
            {
                emit_line("OK_NATIVE scope=hardware timer=preempted\n");
            }
        }
        else
        {
            const auto& cause = trap.value();
            const bool linux = process->resources().personality == Personality::linux;
            constexpr auto profile = lu::configured_native_profile();
            u32 instruction = 0;
            if constexpr (
                profile == lu::Profile::mips || profile == lu::Profile::mips64 || profile == lu::Profile::loongarch64
            )
            {
                if (linux && cause.kind == hw::TrapKind::exception
                    && (cause.vector == 9 || cause.vector == 12 || cause.vector == 13))
                {
                    const uptr offset = profile != lu::Profile::loongarch64 && (cause.error_code & 0x80000000) ? 4 : 0;
                    static_cast<void>(uaccess::copy_from_user(
                        process->resources().vm().native_space,
                        &instruction,
                        running->native_frame.pc + offset,
                        sizeof(instruction)
                    ));
                }
            }
            auto fault =
                linux ? linux_fault<profile>(cause, running->native_frame, instruction) : sched::PendingSignalInfo{};
            const bool paging = !fault.signal && cause.kind == hw::TrapKind::page_fault;
            auto file = ModuleFaultResult::none;
            if (paging
                && (budget.handled_fault || resolve_user_fault(process->resources(), cause, translations, &file)))
            {
                smp::count_syscall_family(smp::KernelFamily::cow_fault, !lock.held(), false, false);
            }
            else if (file != ModuleFaultResult::resolved) // Otherwise retry the load or store.
            {
                lock.take();
#if defined(OK_STEP_SIGNALS)
                if (linux)
                {
                    if (!fault.signal)
                    {
                        auto& vm = process->resources().vm();
                        const sched::AddressSpaceGate::Hold mm{vm.mm};
                        const bool bus = file == ModuleFaultResult::bus_error;
                        fault.signal = bus ? job::translate(job::generic, job::linux_numbering<profile>, 7) : 11;
                        fault.code =
                            bus || file == ModuleFaultResult::segmentation || vm.memory.contains(cause.fault_address, 1)
                                ? 2
                                : 1;
                        fault.value = cause.fault_address;
                    }
                    const SignalHold signals;
                    if (!private_signal_deliver(kernel, *process, *running, false, &fault))
                    {
                        emit("OK_NATIVE scope=hardware fault=contained\n");
                    }
                }
                else
#endif
                {
                    finish_file_fault(kernel, *process, chosen.pid, file);
                }
            }
        }
    }
    // A call whose wait the owner settled above is not dispatched again; a
    // syscall the thread trapped after entering with that result is.
    if (!(owned_settled && !trapped_this_step) && running->native_active && running->syscall_pending)
    {
#ifdef OK_SERVICE_POINT
        OK_SERVICE_POINT(dispatches);
#endif
        // A newly trapped syscall of an unlocked row runs without the kernel
        // lock, as does a retained pipe call. Locked routes check for a freeze.
        constexpr auto profile = lu::configured_native_profile();
        const bool linux = process->resources().personality == Personality::linux;
        auto& classified = budget.classified;
        if (linux && !trapped_this_step)
        {
            classified = Classified{lu::NativeBridge<profile>::syscall_number(running->native_frame)};
        }
        const auto io = linux ? io_call(classified.operation())
                              : io_call(static_cast<syscall::Number>(hw::syscall(running->native_frame).number));
        const bool fresh = trapped_this_step && !lock.held() && !linux_udp_delay_slot;
        auto route = [&]() -> SyscallRoute
        {
            if (fresh)
            {
                return linux ? route_linux<profile>(kernel, *process, *running, classified)
                             : route_native(kernel, *process, *running);
            }
            // resume_needs_lock already checked the retained call's thread count.
            if (!lock.held() && !trapped_this_step && !deferred_trap && !dispatch_policy::bkl_dispatch_forced)
            {
                if (const auto call = pipe_continuation(*running); call.object.pool)
                {
                    SyscallRoute resumed;
                    resumed.free = true;
                    resumed.family = call.stream ? smp::KernelFamily::unix_socket : smp::KernelFamily::pipe;
                    resumed.continuation = call;
                    return resumed;
                }
            }
            SyscallRoute held;
            held.family = linux ? dispatch_policy::linux_family(classified.operation())
                                : dispatch_policy::native_family(hw::syscall(running->native_frame).number);
            return held;
        }();
        if (!route.free && lock.take_for(chosen.pid))
        {
            // Frozen while it waited for the lock: the trap stays as it was.
            smp::detail::owner_add(smp::evidence_cpus[cpu].frozen_skips);
            running->syscall_deferred = true;
            running->syscall_delay_slot = linux_udp_delay_slot;
            put_prev();
            return runtime_failure.ok();
        }
        const bool module_retry = static_cast<bool>(running->module_read);
        const bool module_closed = module_retry && !resume_module_read(kernel, *process, *running, route);
        if (!module_retry && !fresh && !route.free)
        {
            refine_held_route(
                kernel,
                *process,
                *running,
                route,
                !lock.caller_held() && !dispatch_policy::bkl_dispatch_forced,
                classified
            );
        }
        recheck_socket_route(kernel, *process, route);
        const auto* target = route.pinned ? route.pinned->get() : nullptr;
        const auto device =
            target && target->module_file && target->node ? target->node->module_device() : fs::ModuleDevice{};
        const bool queue = device.major == fs::events_major && device.minor == fs::events_minor;
        queue_resume = direct && module_retry && !module_closed && queue && !trapped_this_step;
        budget.wait_return = route.family == smp::KernelFamily::poll || queue
                             || (linux && ImmediatePoll::epoll_number(classified.number()));
        std::optional<posix::PosixService::FileBinding> file_binding;
        if (binds_route_pin(route))
        {
            file_binding.emplace(kernel.posix(), route.fd, &*route.pinned);
        }
        // The signal gate (WP7b) for the calls that read or write signal state:
        // the signal family (free or not) and the locked process and wait calls
        // (fork, exec, exit, wait, setpgid...). Taken after the kernel lock;
        // released before anything below takes the kernel lock again.
        std::optional<SignalHold> signals;
        using F = smp::KernelFamily;
        if (route.family == F::signal || (!route.free && (route.family == F::process || route.family == F::wait)))
        {
            signals.emplace();
        }
        bool complete = true;
        i64 result{};
#ifdef OK_PRIVATE_PPC32_SIGNAL
        sched::ThreadId ppc_prepared_clone{};
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        sched::ThreadId n64_prepared_clone{};
#endif
        bool signal_frame = false;
        if (route.free)
        {
            smp::FreeSyscallScope free_scope(cpu, kernel.scheduler().cpu_count());
            const bool detached = direct && fresh && !retained.held && budget.entries < ReturnBudget::max_entries
                                  && route.family == F::signal && !smp::return_work[cpu].pending();
            result = free_call(
                kernel,
                *process,
                *running,
                route,
                complete,
                fresh ? budget.sample : 0,
                classified,
                detached ? &signal_frame : nullptr
            );
            // The handler reached work still under the kernel lock before any
            // side effect (WP7a): the call runs again under the lock, counted
            // as a bail-out.
            if (smp::take_locked_retry())
            {
                free_scope.retried();
                route.free = false;
                route.bail_out = true;
                complete = true;
                result = 0;
                static_cast<void>(take_free_sigpipe());
            }
        }
        // Queue an owed SIGPIPE under the signal gate after dropping any network gate,
        // before the result is published (signal state, WP7b).
        if (const auto owed = route.free ? take_free_sigpipe() : 0)
        {
            queue_pipe_sigpipe(kernel, *process, owed);
        }
        // The kernel lock ranks below the signal gate: a retried call gives the
        // gate back before it takes the lock and holds it again after.
        const bool retry_signals =
            !route.free && route.bail_out && trapped_this_step && !lock.held() && signals.has_value();
        if (retry_signals)
        {
            signals.reset();
        }
        if (!route.free && route.bail_out && trapped_this_step && !lock.held() && lock.take_for(chosen.pid))
        {
            // A retried call whose group froze while it waited for the lock:
            // the trap stays as it was.
            smp::count_syscall_family(route.family, false, true);
            smp::detail::owner_add(smp::evidence_cpus[cpu].frozen_skips);
            running->syscall_deferred = true;
            running->syscall_delay_slot = linux_udp_delay_slot;
            file_binding.reset();
            drop_route_pin(route);
            put_prev();
            return runtime_failure.ok();
        }
        if (retry_signals)
        {
            signals.emplace();
        }
        smp::count_syscall_family(route.family, route.free, route.bail_out);
        if (route.free && route.named)
        {
            smp::count_free_syscall(*route.named);
        }
        // A locked socket call or a socket wait's resume holds the network
        // service gate (after the kernel lock: rank order) until its dispatch
        // returned (WP7a).
        // The dispatch chain below asks the signal calls first
        // (private_signal_call) and a socket call may raise a signal: the
        // signal gate (12) is held before the network gate (13).
        std::optional<net::ServiceScope> net_service;
        if (!route.free && (route.family == smp::KernelFamily::net || owns_net_state(*process, *running)))
        {
            if (!signals)
            {
                signals.emplace();
            }
            net_service.emplace();
        }
        // A free call ran already (free_call); the chain below is the locked
        // dispatch. (Written as an empty branch so the chain's own else
        // clauses bind unambiguously.)
        if (route.free)
        {
        }
        else if (rejected_socket)
        {
            result = -9;
        }
        else
            // Captured Linux ownership precedes signal-call/frame decoding and all
            // synchronous continuations. Resume never rereads syscall arguments.
            if (const auto object = linux_udp_receive_object(*running); object.pool)
            {
                complete = false;
                if (auto status = resume_linux_udp_receive(kernel, *process, *running, object); !status)
                {
                    static_cast<void>(linux_udp_receive_invariant(status));
                }
            }
            else
#if defined(OK_STEP_SIGNALS)
                if ((route.family != F::signal && route.family != F::timer)
                    || !private_signal_call(kernel, *process, *running, complete, result))
#endif
            {
                if (const auto object = native_udp_receive_object(*running); object.pool)
                {
                    result = resume_native_udp_receive(kernel, *process, object, complete);
                }
                else if (const auto object = thread_wait_object(pty_waits, *running); object.pool)
                {
                    result = resume_pty_io(kernel, *process, object, complete);
                }
                else if (const auto object = thread_wait_object(child_waits, *running); object.pool)
                {
                    result = resume_child_wait(kernel, *process, object, complete);
                }
                else if (const auto pipe = pipe_continuation(*running); pipe.object.pool)
                {
                    result = pipe.writing ? resume_pipe_write(kernel, *process, pipe.object, complete)
                                          : resume_pipe_read(kernel, *process, pipe.object, complete);
                }
                else if (const auto lock_result = resume_lock(kernel, *process, *running, complete))
                {
                    result = *lock_result;
                }
                // Only a re-dispatch: a newly trapped syscall never takes a stored result.
                else if (
                    const auto stored = trapped_this_step || deferred_trap ? std::nullopt : cpu_control_resume(*running)
                )
                {
                    result = *stored;
                }
                else if (captured_socket(*running))
                {
                    complete = false;
                    result = 0;
                    dispatch_captured_socket(kernel, *process, *running);
                }
                else if (linux && legacy_time::matches<profile>(classified.number()))
                {
                    const auto wall = time::public_clock(0);
                    const auto destination = lu::NativeBridge<profile>::argument<0>(running->native_frame);
                    result = wall ? legacy_time::result<profile>(
                                        process->resources().native_space,
                                        static_cast<uptr>(destination),
                                        wall.value()
                                    )
                                  : -5;
                }
                else if (linux && classified.number() == rseq::number<profile>)
                {
                    using Bridge = lu::NativeBridge<profile>;
                    const auto& frame = running->native_frame;
                    result = rseq::registrations[running->entry_stack.slot].update(
                        process->resources().native_space,
                        static_cast<uptr>(Bridge::argument<0>(frame)),
                        static_cast<u32>(Bridge::argument<1>(frame)),
                        static_cast<u32>(Bridge::argument<2>(frame)),
                        static_cast<u32>(Bridge::argument<3>(frame)),
                        cpu
                    );
                }
                else if (linux && classified.number() - xattr::first<profile> < 12)
                {
                    result = xattr::dispatch<profile>(
                        kernel.posix(),
                        process->resources().native_space,
                        running->native_frame
                    );
                }
                else if (linux && lu::queue_arguments(classified.operation()))
                {
                    result = queue_call(kernel, *process, *running, classified.operation(), complete);
                    if (!complete)
                    {
                        bind_descriptor_wait(kernel, *process, *running);
                    }
                }
                else if (linux && (classified.batch() || route_transfer_call(kernel, *process, *running, classified)))
                {
                    result = linux_udp_delay_slot ? -95 : dispatch_batch(kernel, *process, *running, complete);
                }
                // A replacement may even route the saved connect to another socket family.
                else if (module_closed)
                {
                    result = event::hooks.abandoned ? event::hooks.abandoned(running->wait_registration.ticket()) : -9;
                }
                else if (unix_connect_replaced(*process, *running))
                {
                    result = -9;
                }
                else if (
                    (process->resources().personality == Personality::native
                     && native_unix_path_call(hw::syscall(running->native_frame), kernel.scheduler(), *process)
                            != lu::UnixPathCall::none)
                    || (linux && classified.socket_family()
                        && linux_unix_path_call<lu::configured_native_profile()>(
                               running->native_frame,
                               kernel.scheduler(),
                               *process
                           ) != lu::UnixPathCall::none)
                )
                {
                    if (linux_udp_delay_slot)
                    {
                        result = -95;
                    }
                    else
                    {
                        result = process->resources().personality == Personality::linux
                                     ? linux_bootstrap::
                                           dispatch<profile, file_io::linux_offset<profile>, file_io::FileCalls>(
                                               kernel,
                                               chosen.pid,
                                               running->native_frame,
                                               complete,
                                               [&](hw::Syscall call, bool& done)
                                               { return dispatch(kernel, chosen.pid, call, done); },
                                               {},
                                               classified
                                           )
                                     : dispatch(kernel, chosen.pid, hw::syscall(running->native_frame), complete);
                    }
                    if (!complete)
                    {
                        bind_descriptor_wait(kernel, *process, *running);
                    }
                }
                else if (
                    (!linux || classified.socket_family())
                    && (tcp_immediate_frame(kernel, *process, *running)
                        || (linux && linux_udp_frame(kernel, *process, *running)))
                )
                {
                    // A replacement cannot supply a missing trap capture.
                    result = linux_udp_delay_slot ? -95 : -9;
                }
                else
                {
                    result =
                        process->resources().personality == Personality::linux
                            ? linux_bootstrap::dispatch<profile, file_io::linux_offset<profile>, file_io::FileCalls>(
                                  kernel,
                                  chosen.pid,
                                  running->native_frame,
                                  complete,
                                  [&](hw::Syscall call, bool& done)
                                  { return dispatch(kernel, chosen.pid, call, done); },
                                  [&](sched::ThreadControlBlock& created)
                                  {
                                      const auto prepared = prepare_native_thread(created);
                                      if (!prepared)
                                      {
                                          return prepared;
                                      }
                                      rseq::registrations[created.entry_stack.slot] = {};
#ifdef OK_PRIVATE_PPC32_SIGNAL
                                      if (!private_ppc_inherit(*process, *running, *process, created, true)
                                          || !private_ppc_state(*process, created)
                                                  ->stage_relocation(
                                                      private_ppc_identity(*process, created),
                                                      created.native_frame,
                                                      private_ppc_backend::capability()
                                                  ))
                                      {
                                          const auto retired = retire_native_thread(created);
                                          if (!retired && created.entry_stack.pool)
                                          {
                                              stranded_entry_stacks[created.entry_stack.slot] = {
                                                  {created.owner, created.tid},
                                                  created.entry_stack
                                              };
                                              created.entry_stack = {};
                                              created.kernel_stack_top = 0;
                                              runtime_failure = retired;
                                              started = false;
                                          }
                                          return Status::fault("private PPC clone signal context inheritance failed");
                                      }
                                      ppc_prepared_clone = created.tid;
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
                                      if (!private_n64_inherit(*process, *running, *process, created)
                                          || !private_n64_state(*process, created)
                                                  ->stage_relocation(
                                                      private_n64_identity(*process, created),
                                                      created.native_frame,
                                                      private_n64_backend::capability()
                                                  ))
                                      {
                                          const auto retired = retire_native_thread(created);
                                          if (!retired && created.entry_stack.pool)
                                          {
                                              stranded_entry_stacks[created.entry_stack.slot] = {
                                                  {created.owner, created.tid},
                                                  created.entry_stack
                                              };
                                              created.entry_stack = {};
                                              created.kernel_stack_top = 0;
                                              runtime_failure = retired;
                                              started = false;
                                          }
                                          return Status::fault("private n64 clone signal context inheritance failed");
                                      }
                                      n64_prepared_clone = created.tid;
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
                                      if (!private_mips_inherit(*running, created))
                                      {
                                          // The scheduler has not published this child yet.
                                          const auto retired = retire_native_thread(created);
                                          if (!retired && created.entry_stack.pool)
                                          {
                                              stranded_entry_stacks[created.entry_stack.slot] = {
                                                  {created.owner, created.tid},
                                                  created.entry_stack
                                              };
                                              created.entry_stack = {};
                                              created.kernel_stack_top = 0;
                                              runtime_failure = retired;
                                              started = false;
                                          }
                                          return Status::fault("private MIPS clone signal context inheritance failed");
                                      }
#endif
                                      return Status::success();
                                  },
                                  classified
                              )
                            : dispatch(kernel, chosen.pid, hw::syscall(running->native_frame), complete);
                }
            }
        // Released in reverse rank order: the network gate (13), then the
        // signal gate (12).
        net_service.reset();
        signals.reset();
        // A free call leaves its process and thread in place; a locked one
        // (exit, exec) may have ended them: look again under the lock.
        auto* after = route.free ? process : kernel.scheduler().find(chosen.pid);
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
        if (n64_prepared_clone)
        {
            auto* child = kernel.scheduler().find_thread(chosen.pid, n64_prepared_clone);
            auto* state = after && child ? private_n64_state(*after, *child) : nullptr;
            if (result != static_cast<i64>(n64_prepared_clone) || !state
                || !state->commit_relocation(
                    private_n64_identity(*after, *child),
                    child->native_frame,
                    private_n64_backend::capability()
                ))
            {
                runtime_failure = Status::fault("private n64 clone canonical publication failed");
                started = false;
                return false;
            }
        }
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
        if (ppc_prepared_clone)
        {
            auto* child = kernel.scheduler().find_thread(chosen.pid, ppc_prepared_clone);
            auto* state = after && child ? private_ppc_state(*after, *child) : nullptr;
            if (result != static_cast<i64>(ppc_prepared_clone) || !state
                || !state->commit_relocation(
                    private_ppc_identity(*after, *child),
                    child->native_frame,
                    private_ppc_backend::capability()
                ))
            {
                runtime_failure = Status::fault("private PPC clone canonical publication failed");
                started = false;
                return false;
            }
        }
#endif
        auto* resumed = route.free ? running : kernel.scheduler().find_thread(chosen.pid, chosen.tid);
        step_guard.file_slice = !complete && resumed && file.caller.tid;
        if (route.free && !complete && file.caller.tid)
        {
            // Only an admitted free call may resume without the kernel lock.
            file.unlocked = true;
        }
        if (!route.free && after && resumed && resumed->native_active && !complete)
        {
            bind_descriptor_wait(kernel, *after, *resumed, true);
        }
        const bool published = route.free && route.socket_published;
        if (after && resumed && resumed->native_active && (complete || signal_frame || published))
        {
            auto& current = *resumed;
            current.syscall_pending = false;
            current.console_wait_epoch = 0;
            if (complete && !signal_frame)
            {
                complete_io(current, io, result);
            }
            // A handler or sigreturn has already installed every register.
            // Captured sockets publish under their original description pin.
            const auto status = complete && !signal_frame ? set_result(*after, current.native_frame, result) : Status{};
            if (!status.ok())
            {
                lock.take();
                runtime_failure = status;
                retained.end();
                finish(kernel, chosen.pid, 127);
            }
            else
            {
                completed = (((retained.held || signal_frame) && fresh) || queue_resume) && after == process
                            && resumed == running && resumed->state == sched::ProcessState::running
                            && resumed->slot_state == sched::ThreadSlotState::live
                            && resumed->entry_stack == retained.lease && !resumed->syscall_deferred
                            && !resumed->wait_registration.active()
                            && kernel.scheduler().cpu_slot(cpu).thread == resumed;
#if defined(OK_STEP_SIGNALS)
                if (completed && private_signal_maybe_pending(kernel, *after, *resumed))
                {
                    completed = false;
                }
#endif
            }
        }
        file_binding.reset();
        drop_route_pin(route);
        if (after && resumed && resumed->native_active)
        {
            file_io::settle_stop(kernel, *after);
        }
    }
    // Closing the final pin can itself hang up a PTY. Only here have all
    // the higher-ranked gates of the dispatch been released.
    if (sched::terminal_outbox_pending.load(std::memory_order_acquire))
    {
        lock.take();
        tty_drain_outbox(kernel);
    }
    if (completed && runtime_failure && started)
    {
        // Like a resumed poll, a completed queue read has yet to make
        // its first user entry. Keep the normal signal and rseq checks.
        // Expiry at pick may itself have posted work. The post stays
        // pending and vetoes a repeat, just as for other first entries.
        if (queue_resume && lock.held() && !smp::bkl_thread_frozen(chosen.pid) && !native_shutdown_pending()
            && !steps_closed.load(std::memory_order_acquire)
            && !file_io::stops[process->process_slot()].load(std::memory_order_acquire))
        {
            goto user_entry;
        }
        // Every dispatch scope has ended. A post still vetoes the return.
        lock.release();
        if (!queue_resume && budget.available(kernel, *process, *running))
        {
#ifdef OK_RETURN_POINT
            OK_RETURN_POINT(admitted);
#endif
            trapped_this_step = false;
            owned_settled = false;
            goto user_entry;
        }
    }
    retained.end();
    settle_park(kernel, lock, cpu);
    const bool parked = !cpu && direct && budget.wait_return && running->syscall_pending;
    put_prev();
    if (parked && !smp::return_work[0].pending())
    {
        // Publish idle before checking all queues, as on an empty pick.
        // The outer loop checks posts and deadlines again before halt.
        if (kernel.scheduler().enter_idle(cpu) != sched::SchedulerState::IdleCheck::halt)
        {
            kernel.scheduler().leave_idle(cpu);
        }
    }
    if (!lock.used())
    {
        smp::detail::owner_add(smp::free_cpus[cpu].free_steps);
    }
    // The committing syscall's result is published before leaving all step locals.
    if (native_shutdown_pending())
    {
        return false;
    }
    if (!runtime_failure || !started)
    {
        started = false;
        return false;
    }
    return true;
}
} // namespace ok::user::native

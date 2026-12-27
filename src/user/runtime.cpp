// Native runtime service state, its reports, thread retirement, result encoding,
// process completion and shutdown. The units are mapped in src/user/README.md.
#include "ok/display/seat.hpp"
#include "runtime/private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
void copy_bytes(void* dst, const void* src, usize size)
{
    auto* out = static_cast<std::byte*>(dst);
    auto* in = static_cast<const std::byte*>(src);
    for (usize i = 0; i < size; ++i)
    {
        out[i] = in[i];
    }
}

#if !defined(OK_KERNEL_FREESTANDING) && !defined(OK_HOSTED_OWNER_ROWS)
alignas(4096) std::array<std::byte, memory::KernelEntryStackPool::arena_bytes> entry_stack_arena;
#endif
memory::KernelEntryStackPool entry_stacks;
SyscallOrigins syscall_origins{entry_stacks};
VfsStatContinuation<lu::configured_native_profile()> vfs_continuations{entry_stacks};
constinit RuntimeFlag started{};
Kernel* runtime_kernel{};
constinit smp::RankedSpinLock<smp::LockRank::runtime_status> runtime_status_lock{};
constinit RuntimeFailure runtime_failure{};

void fail_runtime(const Status& status)
{
    const decltype(runtime_status_lock)::Guard guard(runtime_status_lock);
    runtime_failure.store_locked(status);
    started = false;
}

ShutdownOwner original_shutdown_owner{};
// Admission is read by steps on every CPU without the kernel lock.
std::atomic<bool> shutdown_admission_closed{};
bool shutdown_retirement_started{}, shutdown_retirement_completed{};

namespace
{
Status shutdown_failure{};
} // namespace

memory::LeaseTable<QuarantinedEntryStack> stranded_entry_stacks{};

Status cancel_native_vfs_thread(const sched::ThreadControlBlock& thread)
{
    const auto pending = vfs_continuations.pending(thread.owner, thread.tid);
    if (!pending.request)
    {
        return {};
    }
    if (!runtime_kernel)
    {
        return Status::not_initialized("VFS retirement requires its scheduler service owner");
    }
    if (runtime_kernel->scheduler().find_thread(thread.owner, thread.tid) != &thread)
    {
        return Status::denied("VFS retirement requires its canonical native thread");
    }
    return vfs_continuations.cancel(runtime_kernel->scheduler(), pending);
}
Status retire_native_thread(
    sched::ThreadControlBlock& thread
#ifdef OK_PRIVATE_POLL_MASK
    ,
    std::string_view signal_wait_cause
#endif
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    if (linux_udp_receive_object(thread.owner, thread.tid).pool)
    {
        return Status::busy("native thread retirement must first retire its Linux UDP receive owner");
    }
    cpu_control_retire(thread); // Its hotplug record goes first (docs/modules/sysfs.md).
    // No CPU runs the thread: it is the caller, or a quiesced group's sibling
    // (spec 4.8), or it never ran; its lease is inactive (spec 3.10).
    if (auto status = cancel_native_vfs_thread(thread); !status)
    {
        return status;
    }
#ifdef OK_PRIVATE_POLL_MASK
    const auto signal_lease = thread.entry_stack;
#endif
    if (auto status = syscall_origins.retire_checked(thread); !status)
    {
        return status;
    }
    if (auto status = vfs_continuations.retire(thread); !status)
    {
        return status;
    }
#ifdef OK_PRIVATE_POLL_MASK
    poll_signal_masks.restore(thread);
    if (const auto* wait = signal_waits.find(thread))
    {
        private_signal_wait_trace_retire(*wait, signal_wait_cause);
    }
    signal_waits.restore(thread);
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    private_mips_revoke(thread);
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    private_n64_revoke(thread);
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
    private_ppc_revoke(thread);
#endif
#ifdef OK_PRIVATE_POLL_MASK
    if (auto status = validate_entry_stack(entry_stacks, thread); !status)
    {
        return status;
    }
    private_signal_thread_retire(thread.owner, thread.tid, signal_lease);
#endif
    return retire_entry_stack(entry_stacks, thread);
}

Status prepare_native_thread(sched::ThreadControlBlock& thread)
{
    if (linux_udp_receive_object(thread.owner, thread.tid).pool)
    {
        return Status::busy("native thread preparation must not replace a Linux UDP receive owner");
    }
    auto status = prepare_entry_stack(entry_stacks, thread);
    if (status)
    {
        status = syscall_origins.prepare(thread);
        if (status)
        {
            status = vfs_continuations.prepare(thread);
            if (!status)
            {
                syscall_origins.retire(thread);
            }
        }
        if (!status)
        {
            if (auto retired = retire_entry_stack(entry_stacks, thread); !retired)
            {
                status = retired;
            }
        }
    }
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    if (thread.entry_stack.pool)
    {
        private_n64_revoke(thread);
    }
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
    if (thread.entry_stack.pool)
    {
        private_ppc_revoke(thread);
    }
#endif
    if (!status && thread.entry_stack.pool)
    {
        // An unexpected post-reservation corruption must survive destruction of
        // an unpublished TCB. Keep the canonical charge and its recovery handle.
        stranded_entry_stacks[thread.entry_stack.slot] = {{thread.owner, thread.tid}, thread.entry_stack};
        thread.entry_stack = {};
        thread.kernel_stack_top = 0;
        runtime_failure = status;
        started = false;
    }
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    if (status && !private_mips_reset(thread))
    {
        const auto retired = retire_native_thread(thread);
        if (!retired && thread.entry_stack.pool)
        {
            stranded_entry_stacks[thread.entry_stack.slot] = {{thread.owner, thread.tid}, thread.entry_stack};
            thread.entry_stack = {};
            thread.kernel_stack_top = 0;
            runtime_failure = retired;
            started = false;
        }
        return Status::fault("private MIPS signal lease preparation failed");
    }
#endif
    return status;
}

bool emit_entry_stack_stats()
{
    const auto stats = entry_stacks.accounting();
    if (!stats.backing_bytes)
    {
        return false; // Early scheduler diagnostics precede arena activation.
    }
    static memory::KernelEntryStackAccounting previous{};
    static bool emitted{};
    if (emitted && stats.reservations == previous.reservations && stats.releases == previous.releases
        && stats.activations == previous.activations && stats.quarantined_slots == previous.quarantined_slots
        && stats.active_slots == previous.active_slots)
    {
        return false;
    }
    previous = stats;
    emitted = true;
    emit("\nOK_ENTRY_STACKS version=1 scope=actual-user cpu=0 capacity=");
    emit_number(memory::KernelEntryStackPool::capacity);
    emit(" usable_bytes=");
    emit_number(memory::KernelEntryStackPool::usable_bytes);
    emit(" backing_bytes=");
    emit_number(stats.backing_bytes);
    emit(" leased=");
    emit_number(stats.leased_slots);
    emit(" active=");
    emit_number(stats.active_slots);
    emit(" quarantine=");
    emit_number(stats.quarantined_slots);
    emit(" peak=");
    emit_number(stats.peak_slots);
    emit(" reservations=");
    emit_number(stats.reservations);
    emit(" releases=");
    emit_number(stats.releases);
    emit(" activations=");
    emit_number(stats.activations);
    emit(" syscalls=");
    emit_number(entry_total(&EntryCpu::syscalls));
    emit(" timers=");
    emit_number(entry_total(&EntryCpu::timers));
    emit(" faults=");
    emit_number(entry_total(&EntryCpu::faults));
    emit(" rejected=");
    emit_number(entry_total(&EntryCpu::rejections));
    emit(" guards=mapped-canaries smp=0\n");
    report_interrupts();
    return true;
}

namespace
{
Status validate_group_stacks(const sched::ProcessControlBlock& process)
{
    for (const auto& thread : process.thread_records())
    {
        if (auto status = validate_entry_stack(entry_stacks, thread); !status)
        {
            return status;
        }
    }
    return Status::success();
}

Status retire_group_stacks(sched::ProcessControlBlock& process)
{
    if (auto status = validate_group_stacks(process); !status)
    {
        return status;
    }
    for (auto& thread : process.thread_records())
    {
        if (auto status = retire_native_thread(
                thread
#ifdef OK_PRIVATE_POLL_MASK
                ,
                "group"
#endif
            );
            !status)
            return status;
    }
    return Status::success();
}
} // namespace

Status string_from_user(const hw::AddressSpace& space, uptr address, FixedString<256>& result)
{
    result.clear();
    std::array<char, 256> chunk;
    while (result.size() < chunk.size())
    {
        const auto at = address + result.size();
        if (at < address)
        {
            return Status::fault("invalid user string");
        }
        const usize page = hw::page_size - at % hw::page_size;
        const usize left = chunk.size() - result.size();
        usize count = page < left ? page : left;
        // Never fault in the next page speculatively. A short mapping can
        // still contain a terminator before the refused part of this chunk.
        while (!uaccess::copy_from_user(space, chunk.data(), at, count))
        {
            if (count == 1)
            {
                return Status::fault("invalid user string");
            }
            count /= 2;
        }
        usize used = 0;
        while (used < count && chunk[used])
        {
            ++used;
        }
        if (auto status = result.append({chunk.data(), used}); !status)
        {
            return status;
        }
        if (used < count)
        {
            return {};
        }
    }
    return Status::overflow("user string exceeds limit");
}

i64 error(Status status)
{
    return -syscall::ErrnoMapper::errno_for(status);
}

Status encode_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result)
{
    if (process.resources().personality == Personality::linux)
    {
        if (auto status = linux_bootstrap::complete<lu::configured_native_profile()>(frame, result); !status)
        {
            return status;
        }
    }
    else
    {
        hw::set_return_value(frame, result);
    }
    return Status::success();
}

Status set_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result)
{
    syscall_origins.revoke_frame(process, frame);
    if (auto status = encode_result(process, frame, result); !status)
    {
        return status;
    }
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    return private_n64_completion(process, frame, result);
#elif defined(OK_PRIVATE_PPC32_SIGNAL)
    return private_ppc_completion(process, frame, result);
#else
    return Status::success();
#endif
}

void finish(Kernel& kernel, sched::ProcessId pid, i32 code, u8 signal)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    // exit_group (spec 4.8): no other thread of the group runs on a CPU from
    // here on, or the exit is left to the group itself. A kill accepted
    // before the claim decides the status.
    sched::ExitRequest request{code, signal};
    if (!quiesce_for_exit(kernel, pid, request))
    {
        return;
    }
    code = request.code;
    signal = request.signal;
    const auto* initial = kernel.scheduler().find(pid);
    if (!initial)
    {
        return;
    }
    if (initial->state() == sched::ProcessState::zombie || initial->state() == sched::ProcessState::exited)
    {
        runtime_failure = Status::already_exists("native group already completed");
        started = false;
        return;
    }
#ifdef OK_PRIVATE_POLL_MASK
    PrivateChildExit::Completion completion{};
    PrivateChildExit::Adoption adoption{};
    const auto cause = signal ? sched::ChildExitStatus::signaled(signal) : sched::ChildExitStatus::normal(code);
    if (auto status = PrivateChildExit::prepare(
            kernel.scheduler(),
            pid,
            cause,
            private_signal_find,
            [](const sched::ThreadControlBlock& thread) { return signal_waits.real_blocked(thread); },
            completion
        );
        !status)
    {
        runtime_failure = status;
        started = false;
        return;
    }
    if (auto status = PrivateChildExit::prepare_adoption(kernel.scheduler(), pid, private_signal_find, adoption);
        !status)
    {
        runtime_failure = status;
        started = false;
        return;
    }
#endif
    auto cleanup = [&]() -> Status
    {
        cancel_poll(kernel, pid);
        if (auto status = cancel_futex(kernel, pid); !status)
        {
            return status;
        }
        cancel_descriptor_waits(kernel, pid);
        cancel_child_wait(kernel, pid);
        retire_native_udp_receives(kernel, pid);
        const auto linux_udp_retired =
            retire_linux_udp_receives(kernel, pid, {}, LinuxUdpReceiveRetirement::process_exit);
        if (!runtime_failure)
        {
            return runtime_failure;
        }
        if (!linux_udp_retired)
        {
            return linux_udp_retired;
        }
        auto* process = kernel.scheduler().find(pid);
        if (!process)
        {
            return Status::fault("native completion lost process");
        }
        if (auto status = retire_group_stacks(*process); !status)
        {
            return status;
        }
        if (!runtime_failure)
        {
            return runtime_failure;
        }
#ifdef OK_PRIVATE_POLL_MASK
        private_signal_retire(pid);
#endif
        clear_group_tids(kernel, *process);
        if (!runtime_failure)
            return runtime_failure;
        release_process_memory(*process);
        if (!runtime_failure)
            return runtime_failure;
        report_exit();
        for (auto& thread : process->thread_records())
        {
            thread.native_deadline.cancel();
            thread.native_active = false;
        }
        return Status::success();
    };
    auto transition = [&]()
    { return signal ? kernel.scheduler().terminate_process(pid, signal) : kernel.posix().exit(pid, code); };
#ifdef OK_PRIVATE_POLL_MASK
    const auto status = child_exit_transaction(
        cleanup,
        transition,
        [&]
        {
            if (auto status = private_child_exit_commit(kernel, completion); !status)
            {
                return status;
            }
            return private_exit_commit(kernel, pid, completion, adoption);
        }
    );
#else
    auto status = cleanup();
    if (status)
    {
        status = transition();
    }
#endif
    if (!status)
    {
        runtime_failure = status;
        started = false;
    }
}
} // namespace runtime_detail

namespace
{
Status hold_shutdown_failure(Status status)
{
    if (!status && shutdown_failure)
    {
        shutdown_failure = status;
    }
    return shutdown_failure;
}

Status shutdown_runtime_owner(Kernel& kernel)
{
    if (runtime_kernel != &kernel || !original_shutdown_owner.runtime)
    {
        return Status::not_initialized("native shutdown has no original runtime owner");
    }
    return shutdown_failure ? runtime_failure.snapshot() : shutdown_failure;
}

Status original_init_state(Kernel& kernel)
{
    const auto* process = kernel.scheduler().find(original_shutdown_owner.process);
    const auto* leader =
        kernel.scheduler().find_thread(original_shutdown_owner.process, original_shutdown_owner.leader);
    if (!process || !leader || process->pid() != 1 || process->parent_pid()
        || process->execution() != sched::ProcessExecution::user_process
        || process->resources().personality != Personality::native || process->created() || process->departed()
        || !kernel.scheduler().wait_snapshot(*process, *leader).live() || leader->owner != process->pid()
        || !leader->native_active || !process->resources().native_space.root
        || process->resources().native_pages.empty())
    {
        return Status::denied("shutdown original init is not a live native process");
    }
    const auto& ids = process->credentials();
    if (ids.kernel_space || ids.uid || ids.euid || ids.suid || ids.gid || ids.egid || ids.sgid)
    {
        return Status::denied("shutdown original init requires all six root identities");
    }
    if (process->live_count() != 1 || !leader->entry_stack.pool || !leader->kernel_stack_top)
    {
        return Status::denied("shutdown original init must retain its single leader");
    }
    return validate_entry_stack(entry_stacks, *leader);
}

Status shutdown_quiesced_groups(Kernel& kernel, ShutdownOwner owner)
{
    const auto* init = kernel.scheduler().find(owner.process);
    if (!init || !init->children().empty())
    {
        return Status::busy("native shutdown requires original init to reap every child");
    }
    for (const auto& process : kernel.scheduler().processes())
    {
        if (process.execution() != sched::ProcessExecution::user_process || process.pid() == owner.process)
        {
            continue;
        }
        if (process.parent_pid() == owner.process)
        {
            return Status::busy("native shutdown retains an unresolved original-init child");
        }
        if (!process.departed())
        {
            return Status::busy("native shutdown requires quiesced user child groups");
        }
        if (process.resources().native_space.root || !process.resources().native_pages.empty())
        {
            return Status::busy("completed user child still retains native VM ownership");
        }
        for (const auto& thread : process.thread_records())
        {
            if (thread.native_active || thread.entry_stack.pool || thread.kernel_stack_top || thread.syscall_pending
                || thread.wait_registration.active() || thread.native_deadline.armed())
            {
                return Status::busy("completed user child still retains native continuation ownership");
            }
        }
    }
    return {};
}

Status native_retirement_empty(const NativeShutdownReport& report)
{
    if (!report.failure)
    {
        return report.failure;
    }
    if (report.step_active || report.live_user_groups || report.native_threads || report.address_spaces
        || report.mapping_pages || report.backend_spaces || report.active_entries || report.leased_entries
        || report.quarantined_entries || report.stranded_entries || report.quarantined_spaces || report.quarantined_pins
        || report.wait_members || report.signal_owners || report.signal_waits || report.origin_records
        || report.origin_borrows || report.origin_pending || report.vfs_records || report.vfs_pending
        || report.vfs_captures || report.live_objects || report.object_pages || report.object_quarantine)
    {
        return Status::busy("native shutdown retains an execution, continuation or VM owner");
    }
    return {};
}
} // namespace

Result<ShutdownOwner> shutdown_owner(Kernel& kernel)
{
    if (runtime_kernel != &kernel || !original_shutdown_owner.runtime)
    {
        return Status::not_initialized("native runtime has not bound original init");
    }
    return original_shutdown_owner;
}

Result<ShutdownCaller> shutdown_caller(Kernel& kernel)
{
    if (!smp::require_bkl("shutdown_caller"))
    {
        return Status::denied("power validation requires the kernel lock");
    }
    if (auto status = shutdown_runtime_owner(kernel); !status)
    {
        return status;
    }
    if (!started || shutdown_admission_closed)
    {
        return Status::busy("native shutdown caller admission is closed");
    }
    const auto* thread = kernel.scheduler().current_thread();
    const auto* process = kernel.scheduler().find(kernel.scheduler().current_pid());
    if (!process || !thread || process->pid() != original_shutdown_owner.process
        || thread != kernel.scheduler().find_thread(process->pid(), original_shutdown_owner.leader))
    {
        return Status::denied("shutdown caller is not the original init leader");
    }
    if (auto status = original_init_state(kernel); !status)
    {
        return status;
    }
    if (thread->state != sched::ProcessState::running || process->state() != sched::ProcessState::running)
    {
        return Status::denied("shutdown caller is not the canonical running original init leader");
    }
    const auto& ids = process->credentials();
    return ShutdownCaller{
        original_shutdown_owner,
        thread->tid,
        1,
        true,
        {ids.uid, ids.euid, ids.suid, ids.gid, ids.egid, ids.sgid}
    };
}

Status shutdown_preflight(Kernel& kernel, ShutdownOwner owner)
{
    if (auto status = shutdown_runtime_owner(kernel); !status)
    {
        return status;
    }
    if (owner != original_shutdown_owner)
    {
        return Status::denied("native shutdown owner is foreign or stale");
    }
    if (!started || shutdown_admission_closed)
    {
        return Status::busy("native shutdown runtime is not accepting a reservation");
    }
    if (auto status = original_init_state(kernel); !status)
    {
        return status;
    }
    if (entry_stacks.active_on(smp::current_cpu()))
    {
        return Status::busy("native shutdown reservation has an active entry");
    }
    return {};
}

Status shutdown_check_commit(Kernel& kernel, ShutdownOwner owner)
{
    if (auto status = shutdown_preflight(kernel, owner); !status)
    {
        return status;
    }
    if (auto status = shutdown_quiesced_groups(kernel, owner); !status)
    {
        return status;
    }
    // Releasing a lease during native retirement could restart scanout DMA.
    if (display::seat().holder())
    {
        return Status::busy("native shutdown requires release of the display seat");
    }
    // Only the single init leader remains. A live service could be changing
    // its backend frame or wait records without the kernel lock.
    const auto report = shutdown_report(kernel);
    if (!report.failure)
    {
        return report.failure;
    }
    if (report.backend_spaces != report.address_spaces)
    {
        return Status::fault("native shutdown found an unpublished backend address-space owner");
    }
    if (report.quarantined_entries || report.stranded_entries || report.quarantined_spaces || report.quarantined_pins
        || report.object_quarantine || report.quarantined_pages)
    {
        return Status::busy("native shutdown has unresolved quarantined ownership");
    }
    if (report.origin_borrows || report.origin_pending)
    {
        return Status::busy("native shutdown has borrowed or deferred origin retirement");
    }
    if (auto status = kernel.scheduler().shutdown_console_status(); !status)
    {
        return status;
    }
    if (auto status = kernel.scheduler().shutdown_endpoint_status(); !status)
    {
        return status;
    }
    return kernel.vfs().socket_path_reference_count() ? Status::busy("native shutdown retains a socket path reference")
                                                      : Status{};
}

Status shutdown_outer_boundary(Kernel& kernel)
{
    if (smp::current_cpu() != 0)
    {
        return Status::denied("only the boot CPU advances shutdown");
    }
    if (auto status = shutdown_runtime_owner(kernel); !status)
    {
        return status;
    }
#ifdef OK_KERNEL_FREESTANDING
    if (auto status = require_cpu_service_stack(); !status)
    {
        return status;
    }
#endif
    // The BKL alone cannot exclude unlocked steps (spec 1.4).
    if (native_shutdown_pending() || shutdown_admission_closed)
    {
        if (auto status = wait_other_steps(kernel); !status)
        {
            return status;
        }
    }
    if (any_step_active() || entry_stacks.accounting().active_slots)
    {
        return Status::busy("native shutdown requires return from the complete runtime step");
    }
    const auto backend = hw::ownership_report();
    if (!backend.failure)
    {
        return backend.failure;
    }
    return backend.executing ? Status::busy("native backend still owns an active execution frame") : Status{};
}

Status shutdown_close_admission(Kernel& kernel)
{
    if (auto status = shutdown_outer_boundary(kernel); !status)
    {
        return status;
    }
    if (shutdown_admission_closed)
    {
        return Status::already_exists("native shutdown admission was already consumed");
    }
    shutdown_admission_closed = true;
    return {};
}

NativeShutdownReport shutdown_report(Kernel& kernel)
{
    NativeShutdownReport result{};
    auto retain_failure = [&](Status status)
    {
        if (result.failure && !status)
        {
            result.failure = status;
        }
    };
    retain_failure(shutdown_runtime_owner(kernel));
    result.admission_closed = shutdown_admission_closed;
    result.step_active = any_step_active();
    const bool quiesced = result.admission_closed && !result.step_active;
    result.retirement_started = shutdown_retirement_started;
    result.retirement_completed = shutdown_retirement_completed;
    for (const auto& process : kernel.scheduler().processes())
    {
        if (process.execution() != sched::ProcessExecution::user_process)
        {
            continue;
        }
        result.live_user_groups += !process.departed();
        result.address_spaces += process.resources().native_space.root != 0;
        result.mapping_pages += process.resources().native_pages.size();
        for (const auto& thread : process.thread_records())
        {
            result.native_threads += thread.native_active;
            if (quiesced)
            {
                result.wait_members +=
                    thread.wait_registration.active() || thread.native_deadline.armed() || thread.syscall_pending;
            }
        }
    }
    const auto backend = hw::ownership_report();
    retain_failure(backend.failure);
    result.backend_spaces = backend.address_spaces;
    if (backend.executing)
    {
        retain_failure(Status::busy("native backend still executing"));
    }
    const auto entries = entry_stacks.accounting();
    result.active_entries = entries.active_slots;
    result.leased_entries = entries.leased_slots;
    result.quarantined_entries = entries.quarantined_slots;
    for (const auto& entry : stranded_entry_stacks)
    {
        result.stranded_entries += entry.handle.pool != nullptr;
    }
    {
        const decltype(mm_retire_lock)::Guard guard(mm_retire_lock);
        for (const auto& space : quarantined_spaces)
        {
            result.quarantined_spaces +=
                space.used || space.reserved || space.busy || space.space.root || (!space.busy && !space.pages.empty());
            if (!space.busy)
            {
                result.quarantined_pins += space.pinned_count;
            }
        }
    }
    // Preflight can overlap free syscalls. Only their publication words are stable.
    result.wait_members += file_request_count();
    if (quiesced)
    {
        auto members = [&](const auto& waits)
        {
            for (const auto& entry : waits)
            {
                result.wait_members += entry.pid || entry.tid || entry.object.pool;
            }
        };
        members(poll_waits);
        members(futex_waits);
        for (const auto& row : lock_waits.rows)
        {
            for (const auto& wait : row)
            {
                result.wait_members += wait.description != sched::invalid_description;
            }
        }
        for (const auto& slot : pipe_slots)
        {
            result.wait_members += slot.pid || slot.call.object.pool;
        }
        members(pty_waits);
        members(child_waits);
        members(native_udp_receive_waits);
        members(linux_udp_receive_waits);
        for (const auto& entry : linux_udp_receive_waits)
        {
            result.wait_members += entry.reservation != 0;
        }
    }
    retain_failure(linux_udp_receive_store.failure());
    if (linux_udp_receive_store.contained())
    {
        retain_failure(Status::fault("Linux UDP owner store is contained"));
    }
    auto objects = [&](const auto& pool)
    {
        retain_failure(pool.ownership_status());
        const auto info = pool.accounting();
        result.live_objects += info.live_objects;
        result.object_pages += info.backing_pages;
        result.object_quarantine += info.quarantined_pages;
    };
    objects(poll_objects);
    objects(futex_objects);
    objects(pipe_read_objects);
    objects(pipe_write_objects);
    objects(pty_wait_objects);
    objects(child_wait_objects);
    objects(native_udp_receive_objects);
    objects(linux_udp_receive_objects);
    const auto origins = syscall_origins.ownership();
    result.origin_records = origins.prepared + origins.live + origins.bound;
    result.origin_borrows = origins.borrows;
    result.origin_pending = origins.pending;
    const auto continuations = vfs_continuations.ownership();
    result.vfs_records = continuations.prepared;
    result.vfs_pending = continuations.pending;
    result.vfs_captures = continuations.captured;
#ifdef OK_PRIVATE_POLL_MASK
    {
        const SignalHold signal_hold;
        for (const auto& entry : private_signal_actions)
        {
            result.signal_owners +=
                entry.pid || entry.shared.identity().process || entry.group_kill || entry.deferred_fatal;
            for (auto word : entry.shared.pending_mask().words)
            {
                result.signal_owners += word != 0;
            }
        }
        for (usize i = memory::table_next(private_signal_queues, 0); i < private_signal_queues.size();
             i = memory::table_next(private_signal_queues, i + 1))
        {
            const auto& queue = private_signal_queues[i];
            result.signal_owners += queue.identity().process != 0;
            for (auto word : queue.pending_mask().words)
            {
                result.signal_owners += word != 0;
            }
            const auto& stack = private_signal_altstacks[i];
            result.signal_owners += stack.base || stack.size || stack.flags != sched::SignalAltstack::disable;
        }
        for (const auto& entry : poll_signal_masks.records())
        {
            result.signal_waits += entry.phase != PollSignalMasks::Phase::none;
        }
        for (const auto& entry : signal_waits.records())
        {
            result.signal_waits += entry.phase != decltype(signal_waits)::Phase::none;
        }
    }
#endif
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
    for (const auto& entry : private_mips_states)
    {
        result.signal_owners += entry.state() != PrivateMipsReadiness::State::unverified;
    }
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    for (const auto& entry : private_n64_states)
    {
        result.signal_owners += entry.readiness.state() != PrivateN64Readiness::State::unverified;
    }
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
    for (const auto& entry : private_ppc_states)
    {
        result.signal_owners += entry.initial || entry.initial_relocation
                                || entry.readiness.state() != PrivatePpcReadiness::State::unverified
                                || entry.readiness.transaction() != PrivatePpcReadiness::Transaction::none;
    }
#endif
    result.pool_pages = page_pool.used_count();
    result.user_pages = page_pool.user_count();
    result.pool_pins = page_pool.pinned_count();
    result.pending_pages = page_pool.pending_count();
    result.quarantined_pages = page_pool.quarantined_kernel_page_count();
    const auto files = shared_files.ledger();
    retain_failure(files.first_cleanup_failure);
    result.shared_files = files.files;
    result.shared_aliases = files.aliases;
    result.shared_retiring = files.retiring_files;
    result.shared_frames = files.retained_frames;
    result.shared_reservations = files.reserved_cells;
    const auto resources = kernel.scheduler().resource_drain_report();
    retain_failure(resources.first_failure);
    if (resources.active)
    {
        retain_failure(Status::busy("scheduler resource drain remains active"));
    }
    return result;
}

Status shutdown_retire(Kernel& kernel)
{
    if (auto status = shutdown_outer_boundary(kernel); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (!shutdown_admission_closed)
    {
        return Status::denied("native retirement requires closed admission");
    }
    if (shutdown_retirement_started)
    {
        return Status::already_exists("native shutdown retirement cannot be retried");
    }
    if (auto status = original_init_state(kernel); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = shutdown_quiesced_groups(kernel, original_shutdown_owner); !status)
    {
        return hold_shutdown_failure(status);
    }
    shutdown_retirement_started = true;
    finish(kernel, original_shutdown_owner.process, 0, 0);
    if (!runtime_failure)
    {
        return hold_shutdown_failure(runtime_failure);
    }
    auto trim = [&](auto& pool) { return pool.trim_empty_pages(); };
    if (auto status = trim(poll_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(futex_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(pipe_read_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(pipe_write_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(pty_wait_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(child_wait_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(native_udp_receive_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = trim(linux_udp_receive_objects); !status)
    {
        return hold_shutdown_failure(status);
    }
    started = false;
    if (auto status = hw::release_idle_tables(); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = native_retirement_empty(shutdown_report(kernel)); !status)
    {
        return hold_shutdown_failure(status);
    }
    shutdown_retirement_completed = true;
    return {};
}

Status shutdown_verify_drained(Kernel& kernel)
{
    if (auto status = shutdown_outer_boundary(kernel); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (!shutdown_admission_closed || !shutdown_retirement_completed)
    {
        return Status::denied("native shutdown retirement has not completed");
    }
    if (auto status = kernel.scheduler().shutdown_console_status(); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (auto status = kernel.scheduler().shutdown_endpoint_status(); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (kernel.vfs().socket_path_reference_count())
    {
        return hold_shutdown_failure(Status::busy("native shutdown retains a socket path reference"));
    }
    const auto report = shutdown_report(kernel);
    if (auto status = native_retirement_empty(report); !status)
    {
        return hold_shutdown_failure(status);
    }
    if (report.pool_pages || report.user_pages || report.pool_pins || report.pending_pages || report.quarantined_pages
        || report.shared_files || report.shared_aliases || report.shared_retiring || report.shared_frames
        || report.shared_reservations)
    {
        return hold_shutdown_failure(Status::busy("native shutdown retains page or shared-file ownership"));
    }
    return {};
}

Status runtime_status()
{
    return shutdown_failure ? runtime_failure.snapshot() : shutdown_failure;
}

Status terminate_native_process(Kernel& kernel, u64 pid, u8 signal)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    const auto* process = kernel.scheduler().find(pid);
    if (!pid || !process)
    {
        return Status::not_found("native termination process not found");
    }
    if (process->execution() != sched::ProcessExecution::user_process
        || process->state() == sched::ProcessState::created)
    {
        return Status::invalid_argument("native termination requires a published user process");
    }
    if (process->state() == sched::ProcessState::zombie || process->state() == sched::ProcessState::exited)
    {
        return Status::already_exists("native process has already completed");
    }
    if (!signal || signal > SignalActionCodec<lu::configured_native_profile()>::max_signal)
    {
        return Status::invalid_argument("invalid native termination signal");
    }
    if (runtime_kernel != &kernel)
    {
        return Status::not_initialized("native termination requires its service owner");
    }
    if (!runtime_failure)
    {
        return runtime_failure;
    }
    if (!started)
    {
        return Status::not_initialized("native termination requires a running service");
    }
    if (entry_stacks.active_on(smp::current_cpu()))
    {
        return Status::busy("native termination requires an inactive entry boundary");
    }
    if (!process->resources().native_space.root || process->resources().native_pages.empty())
    {
        return Status::invalid_argument("native termination requires a retained address space");
    }
    usize live{};
    for (const auto& thread : process->thread_records())
    {
        if (kernel.scheduler().wait_snapshot(*process, thread).live())
        {
            if (!thread.native_active || !thread.entry_stack.pool || !thread.kernel_stack_top)
            {
                return Status::invalid_argument("native termination requires live native threads and entry leases");
            }
            if (auto status = validate_entry_stack(entry_stacks, thread); !status)
            {
                return status;
            }
            ++live;
        }
    }
    if (!live)
    {
        return Status::invalid_argument("native termination has no live native thread");
    }
    // The rescue kill never waits (spec 4.8, WP7b; runtime/smp.cpp).
    if (!claim_rescue_exit(kernel, pid, signal))
    {
        return Status::interrupted("native termination left to the group");
    }
    finish(kernel, pid, 0, signal);
    return runtime_failure;
}

void release_process(Kernel& kernel, u64 pid)
{
    cancel_poll(kernel, pid);
    if (!cancel_futex(kernel, pid))
    {
        return;
    }
    cancel_descriptor_waits(kernel, pid);
    cancel_child_wait(kernel, pid);
    retire_native_udp_receives(kernel, pid);
    const auto linux_udp_retired = retire_linux_udp_receives(kernel, pid, {}, LinuxUdpReceiveRetirement::process_exit);
    if (!runtime_failure)
    {
        return;
    }
    if (!linux_udp_retired)
    {
        runtime_failure = linux_udp_retired;
        started = false;
        return;
    }
    if (auto* process = kernel.scheduler().find(pid))
    {
        if (auto status = retire_group_stacks(*process); !status)
        {
            runtime_failure = status;
            return;
        }
#ifdef OK_PRIVATE_POLL_MASK
        private_signal_retire(pid);
#endif
        clear_group_tids(kernel, *process);
        release_process_memory(*process);
        emit_entry_stack_stats();
        for (auto& thread : process->thread_records())
        {
            thread.native_deadline.cancel();
            thread.wait_registration.cancel();
            thread.native_active = false;
        }
    }
}

void input(char value, sched::WakeSource source)
{
    if (!shutdown_admission_closed && !native_shutdown_pending() && runtime_kernel != nullptr)
    {
        tty_console_input(*runtime_kernel, value, source);
    }
}
} // namespace ok::user::native

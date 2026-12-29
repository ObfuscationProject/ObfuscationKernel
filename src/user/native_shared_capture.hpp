#pragma once

#include "native_syscall_origin.hpp"
#include "ok/user/native_vfs_stat_continuation.hpp"

namespace ok::user::native
{
template <abi::linux_user::Profile Selected>
class SharedNativeCapture final : private NonCopyable
{
public:
    using Origins = SyscallOriginTable<Selected>;
    using Vfs = VfsStatContinuation<Selected>;

    explicit constexpr SharedNativeCapture(memory::KernelEntryStackPool& pool)
        : backend_(pool)
    {
    }

    void set_entry(BackendCapture::Entry entry)
    {
        backend_.set_entry(entry);
    }

    // `process`/`thread` are updated to the canonical records after the entry;
    // see BackendCapture::enter.
    Result<arch::execution::Trap> enter(
        Origins& origins,
        Vfs& vfs,
        sched::ProcessControlBlock*& process,
        sched::ThreadControlBlock*& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler
    )
    {
        auto restart_stage = origins.stage_capture(*process, *thread, view, scheduler);
        if (!restart_stage)
        {
            return restart_stage.status();
        }
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(restart);
#endif
        auto vfs_stage = vfs.stage_capture(*process, *thread, view, scheduler);
        if (!vfs_stage)
        {
            return vfs_stage.status();
        }
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(vfs);
#endif
        // Held from the return from user mode until both observers ran
        // (BackendCapture::SpaceHold).
        BackendCapture::SpaceHold space_hold;
        auto observation = backend_.enter(scheduler, process, thread, view, &space_hold);
        if (!observation)
        {
            return observation.status();
        }
        origins.prepare_words(observation.value(), *process, space_hold);
        // No handoff between observers. The CPU pin and space hold cover both.
        if (!BackendCapture::claim(
                observation.value(),
                BackendCapture::Observer::both,
                scheduler,
                *process,
                *thread,
                view
            ))
        {
            return Status::denied("shared observation no longer names the captured frame");
        }
        auto status = origins.template observe_impl<true>(
            restart_stage.value(),
            observation.value(),
            *process,
            *thread,
            view,
            scheduler
        );
        if (status)
        {
            status = vfs.template observe_impl<true>(
                vfs_stage.value(),
                observation.value(),
                *process,
                *thread,
                view,
                scheduler
            );
        }
        if (!status)
        {
            origins.revoke(*thread);
            vfs.revoke(*thread);
            return status;
        }
        return observation.value().trap();
    }

    Result<arch::execution::Trap> enter(
        Origins& origins,
        Vfs& vfs,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler
    )
    {
        auto* owner = &process;
        auto* current = &thread;
        return enter(origins, vfs, owner, current, view, scheduler);
    }

    void fields(auto&& visit)
    {
        backend_.fields(visit);
    }

private:
    BackendCapture backend_;
};
} // namespace ok::user::native

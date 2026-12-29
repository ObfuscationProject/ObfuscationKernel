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
        sched::SchedulerState& scheduler,
        smp::CpuId cpu = smp::current_cpu(),
        abi::linux_user::ClassifiedCall<Selected>* call = nullptr
    )
    {
        using Classified = abi::linux_user::ClassifiedCall<Selected>;
#if defined(OK_ENABLE_TEST_POINTS) || defined(OK_LOCK_DEBUG)
        constexpr bool joint = false;
#else
        constexpr bool joint = true;
#endif
        if (!thread || !process || cpu != smp::current_cpu())
        {
            return Status::denied("shared capture requires the current owner");
        }
        u64 validated_epoch{};
        if constexpr (joint)
        {
            if (origins.pool_ != backend_.pool_ || vfs.pool_ != backend_.pool_
                || !BackendCapture::canonical(scheduler, *process, *thread, cpu))
            {
                return Status::denied("shared capture belongs to another pool or CPU slot");
            }
            const auto epoch = backend_.pool_->active_epoch(thread->entry_stack, {thread->owner, thread->tid}, view);
            if (!epoch)
            {
                return epoch.status();
            }
            validated_epoch = epoch.value();
        }
        auto restart_stage = origins.stage_impl(*process, *thread, view, scheduler, validated_epoch);
        if (!restart_stage)
        {
            return restart_stage.status();
        }
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(restart);
#endif
        auto vfs_stage = vfs.stage_impl(*process, *thread, view, scheduler, validated_epoch);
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
        auto observation =
            backend_.enter_impl<joint>(scheduler, process, thread, view, &space_hold, validated_epoch, cpu);
        if (!observation)
        {
            return observation.status();
        }
        Classified local;
        auto& classified = call ? *call : local;
        const bool linux = observation.value().trap().kind == arch::execution::TrapKind::syscall
                           && process->resources().personality == sched::UserPersonality::linux;
        if (linux)
        {
            const auto number = abi::linux_user::NativeBridge<Selected>::syscall_number(observation.value().frame());
            if (classified.number() != number)
            {
                classified = Classified{number};
            }
        }
        const auto claim_saved = [&](const BackendCapture::Observation& saved)
        {
            origins.prepare_words(saved, *process, space_hold);
            return BackendCapture::claim(saved, BackendCapture::Observer::both, scheduler, *process, *thread, view);
        };
        if constexpr (!joint)
        {
            if (!claim_saved(observation.value()))
            {
                return Status::denied("shared observation no longer names the captured frame");
            }
        }
        else if (
            TcpSocketcall<Selected>::available && linux && classified.socket() == abi::linux_user::TcpCall::socketcall
        )
        {
            // Restoring the argument array can drop the space hold.
            if (!claim_saved(backend_.save(observation.value())))
            {
                return Status::denied("socketcall recovery changed the captured frame");
            }
        }
        else
        {
            // No callback or handoff since enter_impl validated and published this frame.
            backend_.entries_[observation.value().lease().slot].claimed =
                static_cast<u8>(BackendCapture::Observer::both);
        }
        auto status = origins.template observe_impl<
            true>(restart_stage.value(), observation.value(), *process, *thread, view, scheduler, classified);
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

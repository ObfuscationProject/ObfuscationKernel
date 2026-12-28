#pragma once
#include "ok/sched/scheduler.hpp"

namespace ok::tests
{
// A scheduler of a test takes the memory of its processes from the booted kernel.
inline memory::FrameAllocator* task_frames{};

inline Status bind_task_frames(sched::SchedulerState& scheduler)
{
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    if (!task_frames)
    {
        return {}; // a hosted scheduler allocates from the process
    }
#endif
    if (!task_frames)
    {
        return Status::not_initialized("test scheduler has no frames");
    }
    return scheduler.bind_process_frames(*task_frames, task_frames->free_frames());
}

// Model CPUs and their pins outlive the test unless every return vacates them.
class ModelTasks final : private NonCopyable
{
public:
    explicit ModelTasks(sched::SchedulerState& scheduler)
        : scheduler_(scheduler)
        , status_(bind_task_frames(scheduler))
    {
    }

    ~ModelTasks()
    {
        if (!status_)
        {
            return;
        }
        for (smp::CpuId cpu = 0; cpu < scheduler_.cpu_count(); ++cpu)
        {
            scheduler_.put_prev(cpu);
        }
        for (auto& process : scheduler_.processes())
        {
            const auto pid = process.pid();
            if ((!process.departed() && !scheduler_.exit_process(pid, 0)) || !scheduler_.reap_process(pid))
            {
                smp::count_check(smp::KernelCheck::pin, "model task retirement failed");
            }
        }
        scheduler_.release_idle_pipe_pages();
    }

    explicit operator bool() const
    {
        return status_.ok();
    }

    Status status() const
    {
        return status_;
    }

private:
    sched::SchedulerState& scheduler_;
    Status status_;
};

[[nodiscard]] inline ModelTasks give_task_frames(sched::SchedulerState& scheduler)
{
    return ModelTasks{scheduler};
}
} // namespace ok::tests

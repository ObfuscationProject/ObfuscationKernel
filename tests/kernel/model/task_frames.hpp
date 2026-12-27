#pragma once
#include "ok/sched/scheduler.hpp"

namespace ok::tests
{
// A scheduler of a test takes the memory of its processes from the booted kernel.
inline memory::FrameAllocator* task_frames{};

inline Status give_task_frames(sched::SchedulerState& scheduler)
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
} // namespace ok::tests

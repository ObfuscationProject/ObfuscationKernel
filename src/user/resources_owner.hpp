#pragma once

#include "ok/sched/scheduler.hpp"

namespace ok::user
{
// The process whose resources these are. The caller's own process needs no
// lock: this CPU's slot pins it (spec 3.2 (b)), and a free mmap, munmap,
// mprotect or brk replaces only the caller's own space. Any other process is
// found by a scan of the process slots, which needs the kernel lock or the
// task table (spec 3.2 (c); SchedulerState::processes checks it).
[[nodiscard]] inline const sched::ProcessControlBlock *resources_owner(const sched::SchedulerState &scheduler,
                                                                      const sched::ProcessResources &resources)
{
    if (const auto *own = scheduler.own_slot(scheduler.current_pid()); own && &own->process->resources() == &resources)
        return own->process;
    for (const auto &process : scheduler.processes())
        if (&process.resources() == &resources) return &process;
    return nullptr;
}
} // namespace ok::user

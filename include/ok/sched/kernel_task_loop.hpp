#pragma once

// What the CPU loops and the module loader call of the kernel's blocking
// contexts (src/core/module_tasks.cpp, ok/sched/kernel_tasks.hpp).

#include "ok/core/types.hpp"
#include "ok/sched/kernel_tasks.hpp"

namespace ok::sched
{

// CPU 0's loop, each pass: a quiescent state, due timers, ready tasks,
// grace periods and RCU callbacks. True when it did work.
bool run_kernel_tasks();
// Ready tasks, due timers or ready RCU callbacks: the loop should not idle.
[[nodiscard]] bool kernel_tasks_pending();
// A secondary CPU's loop passed a quiescent state.
void kernel_tasks_quiescent();
// Around an idle wait (an extended quiescent state).
void kernel_tasks_idle(bool entering);
// No armed timer and no pending RCU callback of the module in `slot`.
[[nodiscard]] bool kernel_tasks_clean(usize slot);
[[nodiscard]] KernelTaskStatistics kernel_task_statistics();
[[nodiscard]] u64 kernel_grace_periods();

} // namespace ok::sched

namespace ok::test
{
// Debug SMP boots, after bring-up: a module RCU grace period across every
// online CPU and a kernel window shootdown (OK_SMP_MODULE_SERVICES).
void module_services_smp_check();
// Debug SMP boots, after bring-up: every online CPU races over one module file
// table (OK_SMP_MODULE_FILES, src/core/module_files.cpp); the secondaries run
// their share from their kernel loop through secondary_test_work.
void module_files_smp_check();
[[nodiscard]] bool secondary_test_work(u32 cpu);
} // namespace ok::test

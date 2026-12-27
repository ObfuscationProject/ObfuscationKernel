#pragma once

#include "../modules/tasks_fixture.hpp"
#include "module_loader_checks.hpp"
#include "ok/arch/arch.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/module_services.hpp"
#include "ok/sched/kernel_task_loop.hpp"

// The tasks fixture module for this profile (tests/kernel/modules/tasks.cpp).
extern "C" const std::byte ok_module_fixture_tasks_begin[], ok_module_fixture_tasks_end[];

namespace ok::test
{

// The blocking-context exports of GPU plan K1 rows 8 to 11 called from a real
// module image in this guest. The test point runs on CPU 0 outside any task,
// so the module's waits drive its tasks: each task runs on its own stack
// through the profile's context switch and blocks in msleep, timed and
// interruptible waits, a contended mutex, completions and work items; timers
// fire from the clock; grace periods end and RCU callbacks run. The kernel
// checks the report (results, timing lower bounds, refusals), that every task
// switched back with its stack canary intact, that the module's accounts,
// timers and callbacks are empty afterwards and that every frame returns.
// scope=hardware.
inline Status check_native_module_tasks(Kernel& kernel)
{
    using namespace tasks_fixture;
    using module_loader_check::emit;
    using module_loader_check::emit_number;
    auto& loader = native_module_loader();
    auto& frames = kernel.memory().frames();
    if (!loader.bound())
    {
        return Status::not_initialized("module loader is not bound");
    }
    const auto image = module_loader_check::image(ok_module_fixture_tasks_begin, ok_module_fixture_tasks_end);
    if (image.size() < 64)
    {
        return Status::not_found("tasks fixture module image is not embedded");
    }
    auto& objects = kernel.memory().objects();
    const usize free_before = frames.free_frames() + objects.page_account().used();
    const auto before = sched::kernel_task_statistics();
    const u64 periods_before = sched::kernel_grace_periods();

    auto loaded = loader.load(image);
    if (!loaded)
    {
        return loaded.status();
    }
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return reference.status();
    }
    auto* device = static_cast<TasksFixtureDevice*>(reference.value().object);
    TasksReport report{};
    if (auto status = device->exercise(report); !status)
    {
        return status;
    }
#if defined(OK_LOCK_DEBUG)
    // The fixture deliberately sleeps in a reader. Check only the expected
    // failures before removing them from the normal qualification counters.
    auto& local = smp::rcu_state.local();
    {
        smp::RcuReadGuard guard;
        native_module_task_yield();
    }
    native_module_rcu_read_unlock();
    for (auto check : {smp::RcuCheck::block, smp::RcuCheck::transition, smp::RcuCheck::depth})
    {
        if (local.counts[static_cast<usize>(check)].load() != 1)
        {
            return Status::fault("RCU reader checks missed a violation");
        }
    }
    if (!local.first_site.load() || !local.first_reader.load())
    {
        return Status::fault("RCU reader check lost the first site");
    }
    for (auto check : {smp::RcuCheck::block, smp::RcuCheck::transition, smp::RcuCheck::depth})
    {
        local.counts[static_cast<usize>(check)].store(0);
    }
    local.first_site.store(nullptr);
    local.first_reader.store(nullptr);
#endif
    const auto after = sched::kernel_task_statistics();
    const u64 periods = sched::kernel_grace_periods() - periods_before;
    constexpr u64 sanity = 30'000 * ms; // An upper bound only against a wedged clock.
    if (report.exit_code != 5 || report.unstarted_code != -4 || !report.interrupted || report.tasks_created != 9)
    {
        return Status::fault("kernel task results are wrong");
    }
    if (report.sleep_ns < sleep_ms * ms || report.sleep_ns > sanity || !report.timed_out
        || report.timed_wait_ns < timed_wait_ms * ms || report.timed_wait_ns > sanity)
    {
        return Status::fault("msleep or a timed wait returned early");
    }
    if (report.mutex_counter != 2 * mutex_rounds || report.contentions == 0 || report.completion_woken != 2)
    {
        return Status::fault("mutex or completion results are wrong");
    }
    if (report.ordered_in_order != ordered_items || !report.unbound_overlap || report.cancelled_work_ran
        || report.delayed_ns < delayed_ms * ms || report.delayed_ns > sanity)
    {
        return Status::fault("work queue results are wrong");
    }
    if (report.timer_ns < timer_ms * ms || report.timer_ns > sanity || report.cancelled_timer_ran
        || !report.callback_wait_denied)
    {
        return Status::fault("timer results are wrong");
    }
    if (report.rcu_callbacks != 1 || !report.synchronized_in_task || !report.read_side_wait_denied || periods < 3)
    {
        return Status::fault("RCU results are wrong");
    }
    if (report.refusals != 9)
    {
        return Status::fault("blocking-context refusals are wrong");
    }
    if (after.canary_failures != before.canary_failures || after.live != before.live
        || after.switches - before.switches < 2 * mutex_rounds || after.timers_fired == before.timers_fired)
    {
        return Status::fault("kernel task statistics are wrong");
    }
    auto info = loader.info(module_name);
    if (!info || info.value().memory.heap_bytes != 0 || info.value().memory.pages != 0
        || !sched::kernel_tasks_clean(static_cast<usize>(loaded.value().slot)))
    {
        return Status::fault("the module still holds tasks, queues, timers or callbacks");
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return status;
    }
    if (frames.free_frames() + objects.page_account().used() != free_before || loader.info(module_name))
    {
        return Status::fault("module tasks did not return every frame");
    }

    emit("OK_MODULE_TASKS scope=hardware arch=");
    emit(arch::to_string(kernel.arch().architecture()));
    emit(" tasks=pass created=");
    emit_number(report.tasks_created);
    emit(" switches=");
    emit_number(after.switches - before.switches);
    emit(" sleep=pass sleep_ms=");
    emit_number(report.sleep_ns / ms);
    emit(" timed_wait=pass interruptible=pass mutex=pass contentions=");
    emit_number(report.contentions);
    emit(
        " completion=pass workqueue=pass ordered=pass unbound_overlap=pass delayed=pass timer=pass rcu=pass "
        "grace_periods="
    );
    emit_number(periods);
    emit(" refusals=");
    emit_number(report.refusals);
    emit(" canary=intact frames=balanced\n");
    return Status::success();
}

} // namespace ok::test

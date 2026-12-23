// user::resources_owner (src/user/resources_owner.hpp) on the real scheduler
// with the kernel lock check armed (OK_HOSTED_LOCK_MODEL, OK_LOCK_DEBUG).
// The private PPC and MIPS64 n64 signal states follow a replaced address
// space (private_ppc_space_update, private_n64_space_update), which a free
// mmap, munmap, mprotect or brk runs without the kernel lock. They used to
// find the caller by SchedulerState::processes(), a scan that needs the
// kernel lock or the task table, and counted one bkl_assert per call on those
// two profiles. The caller's own process is resolved through its CPU slot
// instead; a scan is still checked. Host thread as CPU 0; no guest runs
// (scope=model).
#include "ok/sched/scheduler.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "user/resources_owner.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#if !defined(OK_HOSTED_LOCK_MODEL) || !defined(OK_LOCK_DEBUG)
#error "the resources owner model needs the real locks and the lock checks"
#endif

using namespace ok;
using namespace ok::sched;

namespace
{
usize checks{};
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

u64 bkl_asserts()
{
    u64 total = 0;
    for (const auto& cpu : smp::kernel_cpus)
    {
        total += cpu.bkl_asserts.load(std::memory_order_relaxed);
    }
    return total;
}
} // namespace

int main()
{
    auto owned = std::make_unique<Scheduler>();
    auto& scheduler = *owned;
    const auto context = arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000);
    CHECK(scheduler.configure_cpus(2));
    CHECK(scheduler.set_online_cpus(3));
    scheduler.set_native_userland(true);
    auto make = [&](std::string_view name)
    {
        auto pid = scheduler.create_user_process(name, context);
        CHECK(pid);
        scheduler.find_thread(pid.value(), pid.value())->native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        return pid.value();
    };
    const auto caller = make("mke2fs");
    const auto other = make("service");
    auto* caller_process = scheduler.find(caller);
    auto* other_process = scheduler.find(other);
    CHECK(caller_process && other_process);
    const auto picked = scheduler.pick(0); // CPU 0 (this host thread) runs the caller.
    CHECK(picked && picked->ref.pid == caller);
    CHECK(scheduler.own_slot(caller) && !scheduler.own_slot(other));

    // A free call: the runtime armed the kernel lock check and this CPU does
    // not hold the lock.
    smp::arm_bkl_checks();
    CHECK(bkl_asserts() == 0);
    // The caller's own resources: its CPU slot, no scan, nothing counted.
    for (int repeat = 0; repeat < 150; ++repeat)
    {
        CHECK(user::resources_owner(scheduler, caller_process->resources()) == caller_process);
    }
    CHECK(bkl_asserts() == 0);
    // Negative control: another process's resources need the scan, which
    // the lock check still counts without the kernel lock (the guest
    // reported this site, once per mapping change, before the change).
    CHECK(user::resources_owner(scheduler, other_process->resources()) == other_process);
    CHECK(bkl_asserts() == 1);
    const char* site = smp::kernel_cpus[0].first_site.load(std::memory_order_relaxed);
    CHECK(site && std::strcmp(site, "SchedulerState::processes") == 0);
    // Under the kernel lock the scan is admitted; unknown resources are null.
    smp::bkl_lock();
    CHECK(user::resources_owner(scheduler, other_process->resources()) == other_process);
    ProcessResources unknown{};
    CHECK(user::resources_owner(scheduler, unknown) == nullptr);
    smp::bkl_unlock();
    CHECK(bkl_asserts() == 1);
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        CHECK(smp::lock_violation_count(cpu) == 0);
    }
    smp::bkl_checks_armed.store(false, std::memory_order_release);
    std::printf(
        "OK_RESOURCES_OWNER scope=model checks=%zu own_slot_lookups=150 own_asserts=0 scan_asserts=1 guest=0 "
        "hardware_smp=0\n",
        checks
    );
}

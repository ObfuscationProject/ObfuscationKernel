#pragma once

#include "ok/arch/code_publication.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>

namespace ok::smp
{

// The big kernel lock (BKL), a class B lock at the lowest rank. The native
// step and every syscall whose bkl_required row is false run without it
// (free kernel work, ok/smp/kernel_work.hpp); it serializes only boot and CPU
// configuration, modules and driver attach, mount topology, power and
// shutdown, CPU 0's rescue loop and kernel GUI, and the syscalls still marked
// bkl_required (docs/modules/locking.md). Finer locks rank after it. Take and release it only through bkl_lock,
// bkl_try_lock, bkl_unlock and BklGuard, which keep this CPU's mode bits and accounting.
inline constinit RankedSpinLock<LockRank::big_kernel> kernel_lock{};

// One CPU's kernel lock accounting. Only that CPU writes it (a load and a
// store, no read-modify-write atomic); the report sums the CPUs.
struct alignas(64) BklCpu
{
    std::atomic<uptr> acquired{};
    // Acquisitions that found the lock held elsewhere and waited.
    std::atomic<uptr> contended{};
    // Completed kernel work: every release of a stretch marked with
    // bkl_mark_work. An idle scan that found nothing to serve does not count.
    std::atomic<uptr> done{};
};

inline constinit std::array<BklCpu, max_cpus> bkl_cpus{};

namespace detail
{
inline void bkl_acquired(CpuId cpu, bool waited) noexcept
{
    if (cpu >= max_cpus)
    {
        return;
    }
    owner_add(bkl_cpus[cpu].acquired);
    if (waited)
    {
        owner_add(bkl_cpus[cpu].contended);
    }
    set_cpu_mode(cpu, cpu_mode_bkl_held);
}
} // namespace detail

inline void bkl_lock() noexcept
{
    const bool waited = kernel_lock.lock();
    detail::bkl_acquired(current_cpu(), waited);
    arch::synchronize_published_code();
}

// `waited`: earlier failed tries of this acquisition (a CPU that serves its
// interrupts between tries) count it as contended.
[[nodiscard]] inline bool bkl_try_lock(bool waited = false) noexcept
{
    if (!kernel_lock.try_lock())
    {
        return false;
    }
    detail::bkl_acquired(current_cpu(), waited);
    arch::synchronize_published_code();
    return true;
}

// Counts one completed kernel stretch on `cpu` (its `done` word).
inline void bkl_count_done(CpuId cpu) noexcept
{
    if (cpu < max_cpus)
    {
        detail::owner_add(bkl_cpus[cpu].done);
    }
}

// Marks this CPU's current kernel-lock stretch as work for the overlap
// evidence (ok/smp/kernel_work.hpp): it serves a thread, a trap or a device's
// bottom halves. Without the lock it does nothing.
inline void bkl_mark_work() noexcept
{
    if (kernel_lock.owned_by_current_cpu())
    {
        set_cpu_mode(current_cpu(), cpu_mode_kernel_work);
    }
}

inline void bkl_unlock() noexcept
{
    const auto cpu = current_cpu();
    const bool worked = (cpu_mode(cpu) & cpu_mode_kernel_work) != 0;
    clear_cpu_mode(cpu, cpu_mode_bkl_held | cpu_mode_kernel_work);
    if (worked)
    {
        bkl_count_done(cpu);
    }
    kernel_lock.unlock();
}

// The frozen check (a group transition quiesces its threads): an
// acquisition of the kernel lock made on behalf of a thread of `pid` asks it
// after acquiring, and a frozen thread skips trap handling and dispatch.
// Nothing installs it until group transitions freeze; until then no thread
// is frozen and the check answers false.
using BklFrozenCheck = bool (*)(u64 pid) noexcept;
inline constinit BklFrozenCheck bkl_frozen_check{};

[[nodiscard]] inline bool bkl_thread_frozen(u64 pid) noexcept
{
    const auto check = bkl_frozen_check;
    return check != nullptr && check(pid);
}

// Try-only tokens, never waited for (TryToken): one CPU at a time stops or
// restarts a secondary CPU, and one CPU at a time runs the runtime's
// housekeeping sweeps.
inline constinit TryToken hotplug_turn{};
inline constinit TryToken housekeeping{};

class BklGuard final
{
public:
    BklGuard() noexcept
    {
        bkl_lock();
    }

    ~BklGuard()
    {
        bkl_unlock();
    }

    BklGuard(const BklGuard&) = delete;
    BklGuard& operator=(const BklGuard&) = delete;
};

} // namespace ok::smp

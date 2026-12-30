#pragma once

#include "ok/smp/gate.hpp"
#include "ok/smp/kernel_lock.hpp"
#if defined(OK_KERNEL_FREESTANDING)
#include "ok/interrupt/platform.hpp"
#endif

namespace ok::smp
{
inline constinit ServiceDomain<LockRank::signal> signal_gate{};

enum class ProcessPhase : u8
{
    copy,
    mappings,
    image,
    destroy
};
#if defined(OK_HOSTED_LOCK_MODEL)
inline void (*hosted_process_work)(ProcessPhase){};
#endif

// Only at the outermost process transaction, with the owner pinned by
// selection or an exclusive group transition. Never carry a finer lock.
class ProcessWork final
{
public:
    ProcessWork([[maybe_unused]] ProcessPhase phase, [[maybe_unused]] bool safe) noexcept
    {
#if !defined(OK_BKL_DISPATCH_FORCED)
        if (concurrent_locks && safe && kernel_lock.owned_by_current_cpu() && signal_gate.owned_by_current_cpu())
        {
            signal_gate.leave();
            bkl_unlock();
            dropped_ = true;
#if defined(OK_HOSTED_LOCK_MODEL)
            if (hosted_process_work)
            {
                hosted_process_work(phase);
            }
#endif
        }
#endif
    }

    ~ProcessWork()
    {
        if (!dropped_)
        {
            return;
        }
#if defined(OK_KERNEL_FREESTANDING)
        interrupt::lock_kernel_serving_interrupts();
#else
        bkl_lock();
#endif
        bkl_mark_work();
        if (!signal_gate.enter())
        {
            __builtin_trap();
        }
    }

    ProcessWork(const ProcessWork&) = delete;
    ProcessWork& operator=(const ProcessWork&) = delete;

private:
    bool dropped_{};
};
} // namespace ok::smp

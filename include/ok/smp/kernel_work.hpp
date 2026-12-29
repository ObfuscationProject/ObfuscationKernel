#pragma once

#include "ok/smp/kernel_lock.hpp"

#include <array>
#include <atomic>
#include <string_view>

namespace ok::smp
{

// Kernel work without the big kernel lock (spec 1 and 5): the per-CPU mode
// bits other CPUs sample for overlap evidence, the free-work and fine-lock
// evidence counters (OK_SMP_KERNEL, OK_SMP_WAKE, OK_SMP_MM, OK_SMP_AUDIT),
// the kernel lock's annotation checks (require_bkl, check_bkl, counted as
// bkl_asserts) and the free-call retry request.
//
// Mode bits (cpu_modes, ok/smp/lock.hpp): BKL_HELD, SPINNING, KERNEL_WORK,
// KERNEL_FREE and TOP_HALF.
inline constexpr u32 mode_bkl_held = cpu_mode_bkl_held;
inline constexpr u32 mode_spinning = cpu_mode_spinning;
inline constexpr u32 mode_kernel_work = cpu_mode_kernel_work;
inline constexpr u32 mode_kernel_free = cpu_mode_kernel_free;
inline constexpr u32 mode_top_half = cpu_mode_top_half;

// Doing kernel work right now, not waiting: serving work without the kernel
// lock (KERNEL_FREE), or holding the lock in a stretch marked as work
// (bkl_mark_work), so an idle CPU scanning an empty run queue under the lock
// does not count. A free call's device polling is the call's own I/O and
// counts.
[[nodiscard]] inline bool productive(CpuId cpu) noexcept
{
    const auto bits = cpu_mode(cpu);
    if ((bits & mode_spinning) != 0)
    {
        return false;
    }
    return (bits & mode_kernel_free) != 0
           || (bits & (mode_bkl_held | mode_kernel_work)) == (mode_bkl_held | mode_kernel_work);
}

// A device poll with interrupts masked calls this on every pass (a driver
// whose interrupt wait refused). Inside free kernel work (KERNEL_FREE) it
// serves this CPU's pending interrupts through spin_service, so a
// kernel-lock holder waiting for a line routed here is not stalled behind
// the poll. Elsewhere it does nothing.
inline void serve_while_polling() noexcept
{
    require_outside_reader(RcuCheck::block, "device poll");
    rcu_checkpoint();
    if ((cpu_mode(current_cpu()) & mode_kernel_free) != 0)
    {
        serve_while_spinning();
    }
}

// One CPU's kernel-lock check counters (OK_SMP_KERNEL_CHECKS bkl_asserts and
// wait_depth_asserts). Only that CPU writes them (detail::owner_add).
struct alignas(64) KernelCpu
{
    std::atomic<uptr> bkl_asserts{};   // require_bkl, check_bkl and the rules counted with them.
    std::atomic<uptr> depth_asserts{}; // A wait above the locks it may hold (quiesce_root above mm).
    // The first failed assertion's site on this CPU, for the report.
    std::atomic<const char*> first_site{};
};

inline constinit std::array<KernelCpu, max_cpus> kernel_cpus{};

// Per-CPU evidence of the fine-locked paths (OK_SMP_WAKE, OK_SMP_MM,
// OK_SMP_AUDIT), owner-written with detail::owner_add. The packages that
// convert wakeups, memory and the audit feed them; until then they stay zero.
struct alignas(64) EvidenceCpu
{
    // OK_SMP_WAKE
    std::atomic<uptr> remote_wakes{};
    std::atomic<uptr> wake_ipis{};
    std::atomic<uptr> probes{};
    std::atomic<uptr> steals{};
    std::atomic<uptr> deadline_late_max_us{}; // A maximum, not a sum.
    std::atomic<uptr> unqueued{};             // A wait the exhausted channel pool left unlinked.
    std::atomic<uptr> poll_retries{};         // A poll arm with a source no channel covers.
    std::atomic<uptr> group_waits{};          // A group transition that waited for another CPU.
    std::atomic<uptr> frozen_skips{};         // A return from user mode that found its group frozen.
    std::atomic<uptr> exit_deliveries{};      // A pending exit applied at a pick.
    // OK_SMP_MM
    std::atomic<uptr> quiesce_rounds{};
    std::atomic<uptr> kernel_windows{};
    std::atomic<uptr> cow_copied{};
    std::atomic<uptr> cow_reused{};
    std::atomic<uptr> retiring_rejects{};
    std::atomic<uptr> protect_pages{};
    std::atomic<uptr> uaccess_retries{};
    std::atomic<uptr> uaccess_held{};
    // OK_SMP_AUDIT (repairs and poll readiness count as KernelCheck)
    std::atomic<uptr> audit_passes{};
};

inline constinit std::array<EvidenceCpu, max_cpus> evidence_cpus{};

[[nodiscard]] inline u64 evidence_total(std::atomic<uptr> EvidenceCpu::* counter) noexcept
{
    u64 total = 0;
    for (const auto& cpu : evidence_cpus)
    {
        total += (cpu.*counter).load(std::memory_order_relaxed);
    }
    return total;
}

[[nodiscard]] inline u64 evidence_max(std::atomic<uptr> EvidenceCpu::* counter) noexcept
{
    u64 highest = 0;
    for (const auto& cpu : evidence_cpus)
    {
        if (const u64 value = (cpu.*counter).load(std::memory_order_relaxed); value > highest)
        {
            highest = value;
        }
    }
    return highest;
}

// Kernel work without the big kernel lock (spec 1 and 5): the step skeleton
// and every syscall whose bkl_required row is false. Syscall families, in
// report order (OK_SMP_KERNEL_FREE_FAMILIES, OK_SMP_KERNEL_BKL_FAMILIES,
// OK_SMP_KERNEL_BAIL_FAMILIES).
enum class KernelFamily : u8
{
    identity,
    clock,
    file_io,
    fd,
    vfs,
    pipe,
    unix_socket,
    tty,
    net,
    poll,
    futex,
    sleep,
    signal,
    timer,
    mm,
    cow_fault,
    process,
    wait,
    affinity,
    hotplug,
    other,
    count,
};
inline constexpr usize kernel_family_count = static_cast<usize>(KernelFamily::count);
inline constexpr std::array<std::string_view, kernel_family_count> kernel_family_names{
    "identity", "clock",  "file_io", "fd", "vfs",       "pipe",    "unix", "tty",      "net",     "poll", "futex",
    "sleep",    "signal", "timer",   "mm", "cow_fault", "process", "wait", "affinity", "hotplug", "other"
};

// The syscalls OK_SMP_KERNEL_FREE_SYSCALLS names (the former section
// families, so the OS gate's floors carry over).
enum class FreeSyscall : u8
{
    getpid,
    gettid,
    clock_gettime,
    clock_getres,
    read,
    write,
    pread64,
    pwrite64,
    lseek,
    fsync,
    fdatasync,
    count,
};
inline constexpr usize free_syscall_count = static_cast<usize>(FreeSyscall::count);
inline constexpr std::array<std::string_view, free_syscall_count> free_syscall_names{
    "getpid",
    "gettid",
    "clock_gettime",
    "clock_getres",
    "read",
    "write",
    "pread64",
    "pwrite64",
    "lseek",
    "fsync",
    "fdatasync"
};

// One CPU's free-work counters, owner-written (detail::owner_add).
struct alignas(64) FreeCpu
{
    std::atomic<uptr> free_syscalls{};     // Dispatched without the kernel lock.
    std::atomic<uptr> bkl_syscalls{};      // Dispatched holding it.
    std::atomic<uptr> free_steps{};        // Steps that served a thread and never took it.
    std::atomic<uptr> free_concurrent{};   // Free syscalls that saw another CPU productive.
    std::atomic<uptr> free_witnessed{};    // Free syscalls during which another CPU finished kernel work.
    std::atomic<uptr> max_free_parallel{}; // Highest 1 + productive others at a sample.
    std::atomic<uptr> bail_outs{};         // Calls of an unlocked row that a runtime check sent to the lock.
    std::array<std::atomic<uptr>, kernel_family_count> free_families{};
    std::array<std::atomic<uptr>, kernel_family_count> bkl_families{};
    std::array<std::atomic<uptr>, kernel_family_count> bail_families{}; // bail_outs by family.
    std::array<std::atomic<uptr>, free_syscall_count> named{};
};

inline constinit std::array<FreeCpu, max_cpus> free_cpus{};

[[nodiscard]] inline u64 free_total(std::atomic<uptr> FreeCpu::* counter) noexcept
{
    u64 total = 0;
    for (const auto& cpu : free_cpus)
    {
        total += (cpu.*counter).load(std::memory_order_relaxed);
    }
    return total;
}

// Overlap evidence of one free syscall: KERNEL_FREE is set while it runs, so
// other CPUs count it productive; at its end it counts concurrent when another
// CPU was productive at either sample (and neither spun), witnessed when
// another CPU finished kernel work meanwhile (a kernel-lock stretch or a
// free syscall).
class FreeSyscallScope final
{
public:
    explicit FreeSyscallScope(CpuId current = current_cpu(), usize count = max_cpus) noexcept
        : cpu_(current)
        , limit_(count < max_cpus ? count : max_cpus)
    {
        if (cpu_ >= max_cpus)
        {
            return;
        }
        spins_ = cpu_modes[cpu_].spins.load(std::memory_order_relaxed);
        for (CpuId cpu = 0; cpu < limit_; ++cpu)
        {
            if (cpu == cpu_)
            {
                continue;
            }
            done_[cpu] = bkl_cpus[cpu].done.load(std::memory_order_relaxed)
                         + free_cpus[cpu].free_syscalls.load(std::memory_order_relaxed);
            if (productive(cpu))
            {
                ++others_;
            }
        }
        set_cpu_mode(cpu_, cpu_mode_kernel_free);
    }

    ~FreeSyscallScope()
    {
        if (cpu_ >= max_cpus)
        {
            return;
        }
        auto& stats = free_cpus[cpu_];
        if (retried_)
        {
            clear_cpu_mode(cpu_, cpu_mode_kernel_free);
            return;
        }
        if (cpu_modes[cpu_].spins.load(std::memory_order_relaxed) == spins_)
        {
            uptr others = 0;
            bool moved = false;
            for (CpuId cpu = 0; cpu < limit_; ++cpu)
            {
                if (cpu == cpu_)
                {
                    continue;
                }
                others += productive(cpu) ? 1 : 0;
                moved = moved
                        || bkl_cpus[cpu].done.load(std::memory_order_relaxed)
                                   + free_cpus[cpu].free_syscalls.load(std::memory_order_relaxed)
                               != done_[cpu];
            }
            if (others_ > others)
            {
                others = others_;
            }
            if (others != 0)
            {
                detail::owner_add(stats.free_concurrent);
            }
            if (moved)
            {
                detail::owner_add(stats.free_witnessed);
            }
            if (others + 1 > stats.max_free_parallel.load(std::memory_order_relaxed))
            {
                stats.max_free_parallel.store(others + 1, std::memory_order_relaxed);
            }
        }
        clear_cpu_mode(cpu_, cpu_mode_kernel_free);
        detail::owner_add(stats.free_syscalls);
    }

    FreeSyscallScope(const FreeSyscallScope&) = delete;
    FreeSyscallScope& operator=(const FreeSyscallScope&) = delete;

    // The call asked to run again under the kernel lock (request_locked_retry):
    // it is not counted free.
    void retried() noexcept
    {
        retried_ = true;
    }

private:
    CpuId cpu_, limit_;
    bool retried_{};
    uptr spins_{};
    uptr others_{};
    std::array<uptr, max_cpus> done_;
};

namespace detail
{
inline void free_count(std::atomic<uptr> FreeCpu::* counter) noexcept
{
    if (const auto cpu = current_cpu(); cpu < max_cpus)
    {
        owner_add(free_cpus[cpu].*counter);
    }
}
} // namespace detail

// One dispatched syscall's family: free (without the lock) or held. A
// bail-out is a call of an unlocked row that a runtime check (its descriptor,
// its target) sent to the lock; it counts apart from the held families.
// `syscall`: false for kernel work that is no syscall (a copy-on-write
// fault): its family counts, the syscall totals do not.
inline void count_syscall_family(KernelFamily family, bool free, bool bail_out, bool syscall = true) noexcept
{
    const auto cpu = current_cpu();
    if (cpu >= max_cpus || family >= KernelFamily::count)
    {
        return;
    }
    auto& stats = free_cpus[cpu];
    const auto index = static_cast<usize>(family);
    if (free)
    {
        detail::owner_add(stats.free_families[index]);
    }
    else if (bail_out)
    {
        detail::owner_add(stats.bail_outs);
        detail::owner_add(stats.bail_families[index]);
    }
    else
    {
        detail::owner_add(stats.bkl_families[index]);
    }
    if (!free && syscall)
    {
        detail::owner_add(stats.bkl_syscalls);
    }
}

// A free syscall's handler that reaches work still under the kernel lock
// (signal generation, another process's records, a module's handler) before
// any side effect asks for the whole call to run again under the lock
// (WP7a); the step counts it a bail-out. Outside a free syscall the handler
// already holds what it needs: false, and it goes on.
inline constinit std::array<std::atomic<bool>, max_cpus> locked_retry{};

[[nodiscard]] inline bool request_locked_retry() noexcept
{
    const auto cpu = current_cpu();
    if (cpu >= max_cpus || (cpu_mode(cpu) & cpu_mode_kernel_free) == 0)
    {
        return false;
    }
    locked_retry[cpu].store(true, std::memory_order_relaxed);
    return true;
}

// Consumes this CPU's retry request.
[[nodiscard]] inline bool take_locked_retry() noexcept
{
    const auto cpu = current_cpu();
    return cpu < max_cpus && locked_retry[cpu].exchange(false, std::memory_order_relaxed);
}

// Whether this CPU's free call already asked for the retry.
[[nodiscard]] inline bool locked_retry_requested() noexcept
{
    const auto cpu = current_cpu();
    return cpu < max_cpus && locked_retry[cpu].load(std::memory_order_relaxed);
}

inline void count_free_syscall(FreeSyscall name) noexcept
{
    if (const auto cpu = current_cpu(); cpu < max_cpus && name < FreeSyscall::count)
    {
        detail::owner_add(free_cpus[cpu].named[static_cast<usize>(name)]);
    }
}

// The kernel lock checks below count once the runtime armed them.
inline constinit std::atomic<bool> bkl_checks_armed{};

namespace detail
{
inline void kernel_assert(std::atomic<uptr> KernelCpu::* counter, const char* site) noexcept
{
    const auto cpu = current_cpu();
    if (cpu >= max_cpus)
    {
        return;
    }
    auto& self = kernel_cpus[cpu];
    owner_add(self.*counter);
    if (self.first_site.load(std::memory_order_relaxed) == nullptr)
    {
        self.first_site.store(site, std::memory_order_relaxed);
    }
}
} // namespace detail

inline void arm_bkl_checks() noexcept
{
    bkl_checks_armed.store(true, std::memory_order_release);
}

// A path that stays under the big kernel lock (boot, modules, mounts, power,
// CPU 0 rescue, hotplug execution and every syscall still marked
// bkl_required): once armed, refused without the lock. Counted as
// bkl_asserts (OK_SMP_KERNEL_CHECKS). False on a violation.
inline bool require_bkl(const char* site) noexcept
{
    const bool held = !bkl_checks_armed.load(std::memory_order_relaxed) || kernel_lock.owned_by_current_cpu();
    if (!held)
    {
        detail::kernel_assert(&KernelCpu::bkl_asserts, site);
    }
    return held;
}

// The annotation form of require_bkl for kernel-state sites: checked and
// counted where OK_LOCK_DEBUG is defined, nothing otherwise.
inline void check_bkl([[maybe_unused]] const char* site) noexcept
{
    if constexpr (lock_debug_enabled)
    {
        static_cast<void>(require_bkl(site));
    }
}

// Whether this CPU runs the thread (pid, tid) now (its CPU slot names it);
// installed by the native runtime at start. Unset, no thread is anyone's.
using RunsThread = bool (*)(u64 pid, u64 tid) noexcept;
inline constinit RunsThread runs_thread{};

[[nodiscard]] inline bool running_here(u64 pid, u64 tid) noexcept
{
    const auto check = runs_thread;
    return check != nullptr && check(pid, tid);
}

// Per-thread runtime records (indexed by the thread's entry-stack lease,
// spec 4.14): the CPU that runs the thread stages, observes and revokes them
// without the kernel lock (the step runs without it since WP6); any other
// CPU holds the lock. Checked and counted (bkl_asserts) with OK_LOCK_DEBUG.
inline void check_owner_or_bkl(
    [[maybe_unused]] u64 pid,
    [[maybe_unused]] u64 tid,
    [[maybe_unused]] const char* site
) noexcept
{
    if constexpr (lock_debug_enabled)
    {
        if (!running_here(pid, tid))
        {
            static_cast<void>(require_bkl(site));
        }
    }
}

// Whether `cpu` runs free kernel work now (a free syscall, WP6).
[[nodiscard]] inline bool in_kernel_free(CpuId cpu) noexcept
{
    return (cpu_mode(cpu) & mode_kernel_free) != 0;
}

[[nodiscard]] inline bool in_kernel_free() noexcept
{
    return in_kernel_free(current_cpu());
}

// A kernel-lock violation found by its own rule (A9, A10).
inline void count_bkl_violation(const char* site) noexcept
{
    detail::kernel_assert(&KernelCpu::bkl_asserts, site);
}

} // namespace ok::smp

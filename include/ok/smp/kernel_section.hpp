#pragma once

#include "ok/smp/kernel_lock.hpp"

#include <array>
#include <atomic>
#include <string_view>

namespace ok::smp
{

// Kernel sections: a CPU runs one admitted syscall body with the big kernel
// lock released. It touches only its own process's footprint (read-only),
// state behind fine locks and records of its own CPU.
//
// Protocol, per CPU c (record section_records[c]):
//   idle -> working     enter_section, holding the kernel lock (the pin); then
//                       c releases the lock and runs the body.
//   working -> returning leave_section publishes the result and retakes the lock.
//   returning -> committed  under the kernel lock: by c, or by a drainer that
//                       found the record first (a handoff).
//   committed -> idle   c, holding the kernel lock again.
// A pin is set only while holding the kernel lock, so a CPU that holds it
// and drains (drain, drain_all) sees every section that can still touch a
// footprint, waits for the working ones and commits the returning ones
// through section_commit_handler before it mutates anything.
//
// Mode bits (cpu_modes, ok/smp/lock.hpp): BKL_HELD, SECTION, SPINNING,
// KERNEL_WORK, KERNEL_FREE and TOP_HALF.
inline constexpr u32 mode_bkl_held = cpu_mode_bkl_held;
inline constexpr u32 mode_section = cpu_mode_section;
inline constexpr u32 mode_spinning = cpu_mode_spinning;
inline constexpr u32 mode_kernel_work = cpu_mode_kernel_work;
inline constexpr u32 mode_kernel_free = cpu_mode_kernel_free;
inline constexpr u32 mode_top_half = cpu_mode_top_half;

// Doing kernel work right now, not waiting: in a section, serving work
// without the kernel lock (KERNEL_FREE), or holding the lock in a stretch
// marked as work (bkl_mark_work), so an idle CPU scanning an empty run queue
// under the lock does not count. A section's device polling is the section's
// own I/O and counts.
[[nodiscard]] inline bool productive(CpuId cpu) noexcept
{
    const auto bits = cpu_mode(cpu);
    if ((bits & mode_spinning) != 0)
        return false;
    return (bits & (mode_section | mode_kernel_free)) != 0 ||
           (bits & (mode_bkl_held | mode_kernel_work)) == (mode_bkl_held | mode_kernel_work);
}

[[nodiscard]] inline bool in_section(CpuId cpu) noexcept
{
    return (cpu_mode(cpu) & mode_section) != 0;
}

[[nodiscard]] inline bool in_section() noexcept
{
    return in_section(current_cpu());
}

// A device poll with interrupts masked calls this on every pass (a driver
// whose interrupt wait refused). Inside a kernel section it serves this CPU's
// pending interrupts through spin_service: top halves and IPIs only, the
// bottom halves stay with the kernel lock. A kernel-lock holder waiting for
// a line routed here is then not stalled behind the poll. Elsewhere it does
// nothing.
inline void serve_while_polling() noexcept
{
    // A free syscall (KERNEL_FREE, WP6) polls the same way.
    if ((cpu_mode(current_cpu()) & (mode_section | mode_kernel_free)) != 0)
        serve_while_spinning();
}

enum class SectionState : u32
{
    idle,
    working,
    returning,
    committed,
};

// One CPU's section. `pid`, `tid` and the snapshots are written by the owner
// while idle and holding the kernel lock; `result` by the owner before
// `returning`. Others read them only after an acquire load of `state`.
struct alignas(64) SectionRecord
{
    std::atomic<u32> state{};
    u64 pid{};
    u64 tid{};
    i64 result{};
    // Evidence snapshots taken at the pin.
    uptr spins{};
    std::array<uptr, max_cpus> done{};

    [[nodiscard]] SectionState load(std::memory_order order = std::memory_order_acquire) const noexcept
    {
        return static_cast<SectionState>(state.load(order));
    }
    void store(SectionState value, std::memory_order order = std::memory_order_release) noexcept
    {
        state.store(static_cast<u32>(value), order);
    }
};
inline constinit std::array<SectionRecord, max_cpus> section_records{};

// Converted families and decline reasons, in report order.
enum class SectionFamily : u8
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
inline constexpr usize section_family_count = static_cast<usize>(SectionFamily::count);
inline constexpr std::array<std::string_view, section_family_count> section_family_names{
    "getpid", "gettid", "clock_gettime", "clock_getres", "read", "write",
    "pread64", "pwrite64", "lseek", "fsync", "fdatasync"};

enum class SectionDecline : u8
{
    runtime,
    personality,
    number,
    pending,
    console,
    descriptor,
    kind,
    append,
    size,
    fault,
    shadow,
    shutdown,
    count,
};
inline constexpr usize section_decline_count = static_cast<usize>(SectionDecline::count);
inline constexpr std::array<std::string_view, section_decline_count> section_decline_names{
    "runtime", "personality", "number", "pending", "console",
    "descriptor", "kind", "append", "size", "fault", "shadow", "shutdown"};

// One CPU's section counters. Only that CPU writes them (detail::owner_add);
// section_totals sums the CPUs.
struct alignas(64) SectionCpu
{
    std::atomic<uptr> sections{};     // Pins taken.
    std::atomic<uptr> completed{};    // Sections back under the kernel lock.
    std::atomic<uptr> declined{};
    std::atomic<uptr> handoffs{};     // Owner found its result committed by a drainer.
    std::atomic<uptr> concurrent{};   // Non-spinning sections that saw another CPU productive.
    std::atomic<uptr> witnessed{};    // Non-spinning sections during which another CPU's `done` moved.
    std::atomic<uptr> max_parallel{}; // Highest 1 + productive others at a sample.
    std::atomic<uptr> spun{};         // Sections that waited for a lock, gate or device.
    std::atomic<uptr> drains{};
    std::atomic<uptr> drain_waits{};  // Drains that waited for a working section.
    std::atomic<uptr> exclusive_asserts{};
    std::atomic<uptr> drain_asserts{};
    std::atomic<uptr> depth_asserts{};
    std::atomic<uptr> section_asserts{};
    std::atomic<uptr> cow_refused{};
    std::atomic<uptr> purity_faults{};
    std::atomic<uptr> shadow_checked{};
    std::atomic<uptr> shadow_mismatched{};
    std::array<std::atomic<uptr>, section_family_count> families{};
    std::array<std::atomic<uptr>, section_decline_count> declines{};
    // The first failed assertion's site on this CPU, for the report.
    std::atomic<const char *> first_site{};
};
inline constinit std::array<SectionCpu, max_cpus> section_cpus{};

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
    std::atomic<uptr> unqueued{}; // A wait the exhausted channel pool left unlinked.
    std::atomic<uptr> poll_retries{}; // A poll arm with a source no channel covers.
    std::atomic<uptr> group_waits{};     // A group transition that waited for another CPU.
    std::atomic<uptr> frozen_skips{};    // A return from user mode that found its group frozen.
    std::atomic<uptr> exit_deliveries{}; // A pending exit applied at a pick.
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

[[nodiscard]] inline u64 evidence_total(std::atomic<uptr> EvidenceCpu::*counter) noexcept
{
    u64 total = 0;
    for (const auto &cpu : evidence_cpus)
        total += (cpu.*counter).load(std::memory_order_relaxed);
    return total;
}

[[nodiscard]] inline u64 evidence_max(std::atomic<uptr> EvidenceCpu::*counter) noexcept
{
    u64 highest = 0;
    for (const auto &cpu : evidence_cpus)
        if (const u64 value = (cpu.*counter).load(std::memory_order_relaxed); value > highest)
            highest = value;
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
    "identity", "clock", "file_io", "fd", "vfs", "pipe", "unix", "tty", "net", "poll", "futex",
    "sleep", "signal", "timer", "mm", "cow_fault", "process", "wait", "affinity", "hotplug", "other"};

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
    "getpid", "gettid", "clock_gettime", "clock_getres", "read", "write",
    "pread64", "pwrite64", "lseek", "fsync", "fdatasync"};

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

[[nodiscard]] inline u64 free_total(std::atomic<uptr> FreeCpu::*counter) noexcept
{
    u64 total = 0;
    for (const auto &cpu : free_cpus)
        total += (cpu.*counter).load(std::memory_order_relaxed);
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
    FreeSyscallScope() noexcept : cpu_(current_cpu())
    {
        if (cpu_ >= max_cpus)
            return;
        spins_ = cpu_modes[cpu_].spins.load(std::memory_order_relaxed);
        for (CpuId cpu = 0; cpu < max_cpus; ++cpu)
        {
            done_[cpu] = bkl_cpus[cpu].done.load(std::memory_order_relaxed) +
                         free_cpus[cpu].free_syscalls.load(std::memory_order_relaxed);
            if (cpu != cpu_ && productive(cpu))
                ++others_;
        }
        set_cpu_mode(cpu_, cpu_mode_kernel_free);
    }
    ~FreeSyscallScope()
    {
        if (cpu_ >= max_cpus)
            return;
        auto &stats = free_cpus[cpu_];
        if (retried_)
        {
            clear_cpu_mode(cpu_, cpu_mode_kernel_free);
            return;
        }
        if (cpu_modes[cpu_].spins.load(std::memory_order_relaxed) == spins_)
        {
            uptr others = 0;
            bool moved = false;
            for (CpuId cpu = 0; cpu < max_cpus; ++cpu)
            {
                if (cpu == cpu_)
                    continue;
                others += productive(cpu) ? 1 : 0;
                moved = moved || bkl_cpus[cpu].done.load(std::memory_order_relaxed) +
                                         free_cpus[cpu].free_syscalls.load(std::memory_order_relaxed) !=
                                     done_[cpu];
            }
            if (others_ > others)
                others = others_;
            if (others != 0)
                detail::owner_add(stats.free_concurrent);
            if (moved)
                detail::owner_add(stats.free_witnessed);
            if (others + 1 > stats.max_free_parallel.load(std::memory_order_relaxed))
                stats.max_free_parallel.store(others + 1, std::memory_order_relaxed);
        }
        clear_cpu_mode(cpu_, cpu_mode_kernel_free);
        detail::owner_add(stats.free_syscalls);
    }
    FreeSyscallScope(const FreeSyscallScope &) = delete;
    FreeSyscallScope &operator=(const FreeSyscallScope &) = delete;
    // The call asked to run again under the kernel lock (request_locked_retry):
    // it is not counted free.
    void retried() noexcept { retried_ = true; }

  private:
    CpuId cpu_;
    bool retried_{};
    uptr spins_{};
    uptr others_{};
    std::array<uptr, max_cpus> done_{};
};

namespace detail
{
inline void free_count(std::atomic<uptr> FreeCpu::*counter) noexcept
{
    if (const auto cpu = current_cpu(); cpu < max_cpus)
        owner_add(free_cpus[cpu].*counter);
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
        return;
    auto &stats = free_cpus[cpu];
    const auto index = static_cast<usize>(family);
    if (free)
        detail::owner_add(stats.free_families[index]);
    else if (bail_out)
    {
        detail::owner_add(stats.bail_outs);
        detail::owner_add(stats.bail_families[index]);
    }
    else
        detail::owner_add(stats.bkl_families[index]);
    if (!free && syscall)
        detail::owner_add(stats.bkl_syscalls);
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
        return false;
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
        detail::owner_add(free_cpus[cpu].named[static_cast<usize>(name)]);
}

// The runtime closes admission before power-off; WP3's admission reads it.
inline constinit std::atomic<bool> section_admission{};
// require_exclusive checks the kernel lock once secondary CPUs are admitted.
inline constinit std::atomic<bool> exclusive_armed{};

// Commits a returning section's result under the kernel lock; installed at
// runtime start. The record is already `committed` when it is called.
using SectionCommitHandler = void (*)(SectionRecord &) noexcept;
inline constinit SectionCommitHandler section_commit_handler{};

namespace detail
{
[[nodiscard]] inline SectionCpu *section_cpu(CpuId cpu) noexcept
{
    return cpu < max_cpus ? &section_cpus[cpu] : nullptr;
}

inline void section_count(std::atomic<uptr> SectionCpu::*counter, uptr amount = 1) noexcept
{
    if (auto *self = section_cpu(current_cpu()))
        owner_add(self->*counter, amount);
}

inline void section_assert(std::atomic<uptr> SectionCpu::*counter, const char *site) noexcept
{
    auto *self = section_cpu(current_cpu());
    if (self == nullptr)
        return;
    owner_add(self->*counter);
    if (self->first_site.load(std::memory_order_relaxed) == nullptr)
        self->first_site.store(site, std::memory_order_relaxed);
}

inline void section_commit(SectionRecord &record) noexcept
{
    record.store(SectionState::committed);
    if (const auto handler = section_commit_handler; handler != nullptr)
        handler(record);
    else
        section_assert(&SectionCpu::section_asserts, "section commit without a handler");
}

// One other CPU's record: waits for its working section and commits its
// returning one. True when it waited.
inline bool drain_record(SectionRecord &record, SectionState state) noexcept
{
    bool waited = false;
    if (state == SectionState::working)
    {
        // The pin needs the kernel lock this CPU holds: the section can
        // only end, in bounded time.
        waited = true;
        const SpinningScope spinning;
        while ((state = record.load()) == SectionState::working)
            arch::ArchOperations::spin_pause();
    }
    if (state == SectionState::returning)
        section_commit(record);
    return waited;
}

template <bool All> inline void drain(u64 pid) noexcept
{
    const auto self = current_cpu();
    bool waited = false;
    for (CpuId cpu = 0; cpu < max_cpus; ++cpu)
    {
        if (cpu == self)
            continue;
        auto &record = section_records[cpu];
        const auto state = record.load();
        if (state == SectionState::idle || state == SectionState::committed || (!All && record.pid != pid))
            continue;
        waited = drain_record(record, state) || waited;
    }
    section_count(&SectionCpu::drains);
    if (waited)
        section_count(&SectionCpu::drain_waits);
}
} // namespace detail

inline void open_section_admission() noexcept
{
    section_admission.store(true, std::memory_order_release);
}

inline void close_section_admission() noexcept
{
    section_admission.store(false, std::memory_order_release);
}

[[nodiscard]] inline bool section_admission_open() noexcept
{
    return section_admission.load(std::memory_order_acquire);
}

inline void arm_exclusive() noexcept
{
    exclusive_armed.store(true, std::memory_order_release);
}

// Kernel state outside a section's footprint: refused inside a section and,
// once armed, without the kernel lock. False (and counted) on a violation.
inline bool require_exclusive(const char *site) noexcept
{
    const bool exclusive = !in_section() && (!exclusive_armed.load(std::memory_order_relaxed) ||
                                             kernel_lock.owned_by_current_cpu());
    if (!exclusive)
        detail::section_assert(&SectionCpu::exclusive_asserts, site);
    return exclusive;
}

// A path that stays under the big kernel lock (boot, modules, mounts, power,
// CPU 0 rescue, hotplug execution and every syscall still marked
// bkl_required): once armed, refused without the lock. Counted as
// exclusive_asserts, which the OK_SMP_KERNEL_CHECKS line reports as
// bkl_asserts. False on a violation.
inline bool require_bkl(const char *site) noexcept
{
    const bool held = !exclusive_armed.load(std::memory_order_relaxed) || kernel_lock.owned_by_current_cpu();
    if (!held)
        detail::section_assert(&SectionCpu::exclusive_asserts, site);
    return held;
}

// A mutator of `pid`'s footprint: no section of it may be working or returning.
inline bool require_drained(u64 pid, const char *site) noexcept
{
    for (const auto &record : section_records)
    {
        const auto state = record.load();
        if ((state == SectionState::working || state == SectionState::returning) && record.pid == pid)
        {
            detail::section_assert(&SectionCpu::drain_asserts, site);
            return false;
        }
    }
    return true;
}

// Annotation forms of the two contracts for kernel-state sites (A2, A3):
// checked and counted where OK_LOCK_DEBUG is defined, nothing otherwise.
inline void check_exclusive([[maybe_unused]] const char *site) noexcept
{
    if constexpr (lock_debug_enabled)
        static_cast<void>(require_exclusive(site));
}

inline void check_drained([[maybe_unused]] u64 pid, [[maybe_unused]] const char *site) noexcept
{
    if constexpr (lock_debug_enabled)
        static_cast<void>(require_drained(pid, site));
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
inline void check_owner_or_bkl([[maybe_unused]] u64 pid, [[maybe_unused]] u64 tid,
                               [[maybe_unused]] const char *site) noexcept
{
    if constexpr (lock_debug_enabled)
        if (!running_here(pid, tid))
            static_cast<void>(require_exclusive(site));
}

// Whether this CPU runs free kernel work now (a free syscall, WP6).
[[nodiscard]] inline bool in_kernel_free() noexcept
{
    return (cpu_mode(current_cpu()) & mode_kernel_free) != 0;
}

// An exclusive-state violation found by its own rule (A9, A10).
inline void count_exclusive_violation(const char *site) noexcept
{
    detail::section_assert(&SectionCpu::exclusive_asserts, site);
}

// The ranked locks this CPU holds, where OK_LOCK_DEBUG records them.
inline bool require_lock_depth([[maybe_unused]] usize expected, [[maybe_unused]] const char *site) noexcept
{
#if defined(OK_LOCK_DEBUG)
    if (lock_debug_depth(current_cpu()) != expected)
    {
        detail::section_assert(&SectionCpu::depth_asserts, site);
        return false;
    }
#endif
    return true;
}

// A drain holds the kernel lock and nothing a section's CPU could need: at
// most the runtime's signal gate besides it (WP7b; a section takes neither).
inline bool require_drain_locks([[maybe_unused]] const char *site) noexcept
{
    if constexpr (!lock_debug_enabled) return true;
    if (!kernel_lock.owned_by_current_cpu() || lock_debug_holds_above(current_cpu(), LockRank::signal))
    {
        detail::section_assert(&SectionCpu::depth_asserts, site);
        return false;
    }
    return true;
}

// Holding the kernel lock (and at most the signal gate): waits for `pid`'s
// working sections on other CPUs and commits their returning ones.
inline void drain(u64 pid) noexcept
{
    require_drain_locks("drain");
    detail::drain<false>(pid);
}

// The same for every process.
inline void drain_all() noexcept
{
    require_drain_locks("drain_all");
    detail::drain<true>(0);
}

// Holding the kernel lock: the same for another CPU's section only, before
// that CPU leaves (hotplug). Its own loop could finish it as well; draining
// here leaves nothing of that CPU's sections pending once it is told to go.
inline void drain_cpu(CpuId cpu) noexcept
{
    if (cpu >= max_cpus || cpu == current_cpu())
        return;
    auto &record = section_records[cpu];
    const auto state = record.load();
    if (state != SectionState::working && state != SectionState::returning)
        return;
    detail::section_count(&SectionCpu::drains);
    if (detail::drain_record(record, state))
        detail::section_count(&SectionCpu::drain_waits);
}

// Pins a section for (pid, tid) on this CPU and releases the kernel lock,
// which the caller holds (and nothing else).
inline void enter_section(u64 pid, u64 tid) noexcept
{
    const auto self = current_cpu();
    require_lock_depth(1, "section start");
    if (self >= max_cpus)
        return;
    auto &record = section_records[self];
    record.pid = pid;
    record.tid = tid;
    record.result = 0;
    record.spins = cpu_modes[self].spins.load(std::memory_order_relaxed);
    for (CpuId cpu = 0; cpu < max_cpus; ++cpu)
        record.done[cpu] = bkl_cpus[cpu].done.load(std::memory_order_relaxed);
    record.store(SectionState::working);
    set_cpu_mode(self, mode_section);
    detail::owner_add(section_cpus[self].sections);
    bkl_unlock();
    require_lock_depth(0, "section unlocked");
}

// Ends this CPU's section with `result` and returns holding the kernel lock,
// once the result is committed (here or by a drainer). `relock` takes the
// kernel lock: bkl_lock, or a variant that serves device lines meanwhile.
template <typename Relock> inline void leave_section(i64 result, Relock &&relock) noexcept
{
    const auto self = current_cpu();
    require_lock_depth(0, "section end");
    if (self >= max_cpus)
        return;
    auto &record = section_records[self];
    auto &stats = section_cpus[self];
    // Overlap evidence only for a section that never waited, against CPUs
    // that are not waiting either.
    if (cpu_modes[self].spins.load(std::memory_order_relaxed) == record.spins)
    {
        uptr others = 0;
        bool moved = false;
        for (CpuId cpu = 0; cpu < max_cpus; ++cpu)
        {
            if (cpu == self)
                continue;
            others += productive(cpu) ? 1 : 0;
            moved = moved || bkl_cpus[cpu].done.load(std::memory_order_relaxed) != record.done[cpu];
        }
        if (others != 0)
            detail::owner_add(stats.concurrent);
        if (moved)
            detail::owner_add(stats.witnessed);
        if (others + 1 > stats.max_parallel.load(std::memory_order_relaxed))
            stats.max_parallel.store(others + 1, std::memory_order_relaxed);
    }
    else
        detail::owner_add(stats.spun);
    record.result = result;
    clear_cpu_mode(self, mode_section);
    bkl_count_done(self);
    record.store(SectionState::returning);
    relock();
    // Committing the result is work of this stretch.
    set_cpu_mode(self, mode_kernel_work);
    if (record.load() == SectionState::committed)
        detail::owner_add(stats.handoffs);
    else
        detail::section_commit(record);
    record.store(SectionState::idle, std::memory_order_relaxed);
    detail::owner_add(stats.completed);
}

inline void leave_section(i64 result) noexcept
{
    leave_section(result, [] { bkl_lock(); });
}

inline void count_section_family(SectionFamily family) noexcept
{
    if (auto *self = detail::section_cpu(current_cpu()))
        detail::owner_add(self->families[static_cast<usize>(family)]);
}

inline void count_section_decline(SectionDecline reason) noexcept
{
    if (auto *self = detail::section_cpu(current_cpu()))
    {
        detail::owner_add(self->declined);
        detail::owner_add(self->declines[static_cast<usize>(reason)]);
    }
}

} // namespace ok::smp

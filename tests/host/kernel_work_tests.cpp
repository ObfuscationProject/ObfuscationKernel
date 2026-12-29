// Hosted model test for kernel work without the big kernel lock
// (ok/smp/kernel_work.hpp): the kernel lock checks, the mode bits other CPUs
// sample, the free-work evidence and the free-call retry request. Threads
// stand in for CPUs through ScopedHostedCpu; no syscall, user process or
// interrupt executes. Built with OK_LOCK_DEBUG and without it.
#include "ok/smp/bringup.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/kernel_work.hpp"

static unsigned stores;
#define OK_CPU_TIME_STORE() ++::stores
#include "smp/cpu_time.hpp"
#undef OK_CPU_TIME_STORE

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

using namespace ok;

namespace
{

int checks = 0;

void expect(bool condition, const char* what)
{
    ++checks;
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}

template <typename Body>
void on_cpu(smp::CpuId cpu, Body body)
{
    std::thread thread(
        [&]
        {
            const smp::ScopedHostedCpu scoped(cpu);
            body();
        }
    );
    thread.join();
}

// The first failed check's site is kept; later ones count but do not replace
// it. check_bkl counts only where OK_LOCK_DEBUG records holds; count_bkl_violation
// always counts.
void check_assertions()
{
    on_cpu(
        8,
        []
        {
            auto& self = smp::kernel_cpus[8];
            smp::arm_bkl_checks();
            expect(
                !smp::require_bkl("model armed") && self.bkl_asserts.load() == 1,
                "armed require_bkl without the lock passed"
            );
            expect(std::string_view{self.first_site.load()} == "model armed", "first assertion site not kept");
            smp::check_bkl("model annotation");
            expect(
                self.bkl_asserts.load() == (smp::lock_debug_enabled ? 2u : 1u),
                "check_bkl counted in the wrong mode"
            );
            smp::count_bkl_violation("model rule");
            expect(self.bkl_asserts.load() == (smp::lock_debug_enabled ? 3u : 2u), "count_bkl_violation did not count");
            expect(std::string_view{self.first_site.load()} == "model armed", "a later site replaced the first");
            smp::bkl_lock();
            smp::check_bkl("model annotation held");
            expect(self.bkl_asserts.load() == (smp::lock_debug_enabled ? 3u : 2u), "check_bkl under the lock counted");
            smp::bkl_unlock();
            smp::bkl_checks_armed.store(false);
        }
    );
}

// check_owner_or_bkl: a thread's own CPU passes without the lock; any other
// CPU needs the kernel lock (debug builds count, release builds check
// nothing).
void check_owner_rule()
{
    on_cpu(
        10,
        []
        {
            auto& self = smp::kernel_cpus[10];
            smp::runs_thread = [](u64 pid, u64 tid) noexcept
            { return smp::current_cpu() == 10 && pid == 3 && tid == 30; };
            smp::arm_bkl_checks();
            smp::check_owner_or_bkl(3, 30, "model owner");
            expect(self.bkl_asserts.load() == 0, "the owner CPU was refused");
            smp::check_owner_or_bkl(3, 31, "model other thread");
            expect(self.bkl_asserts.load() == (smp::lock_debug_enabled ? 1u : 0u), "another thread's record passed");
            smp::bkl_lock();
            smp::check_owner_or_bkl(4, 40, "model held");
            smp::bkl_unlock();
            expect(self.bkl_asserts.load() == (smp::lock_debug_enabled ? 1u : 0u), "a kernel-lock holder was refused");
            smp::bkl_checks_armed.store(false);
            smp::runs_thread = nullptr;
        }
    );
}

// require_bkl: refused without the kernel lock once armed and counted as
// bkl_asserts; unarmed (boot) it passes. A CPU serving work without the
// kernel lock (KERNEL_FREE) is productive unless it spins.
void check_bkl_and_free_mode()
{
    on_cpu(
        12,
        []
        {
            auto& self = smp::kernel_cpus[12];
            expect(
                smp::require_bkl("model bkl unarmed") && self.bkl_asserts.load() == 0,
                "unarmed require_bkl without the lock failed"
            );
            smp::arm_bkl_checks();
            expect(
                !smp::require_bkl("model bkl armed") && self.bkl_asserts.load() == 1,
                "armed require_bkl without the lock passed"
            );
            smp::bkl_lock();
            expect(
                smp::require_bkl("model bkl held") && self.bkl_asserts.load() == 1,
                "require_bkl under the lock failed"
            );
            smp::bkl_unlock();
            smp::bkl_checks_armed.store(false);

            expect(!smp::productive(12), "a CPU with no mode counted as productive");
            smp::set_cpu_mode(12, smp::mode_kernel_free);
            expect(smp::productive(12), "a CPU serving work without the kernel lock was not productive");
            {
                const smp::SpinningScope spinning;
                expect(!smp::productive(12), "a spinning free CPU counted as productive");
            }
            smp::clear_cpu_mode(12, smp::mode_kernel_free);
            expect(smp::cpu_mode(12) == 0, "mode bits left behind");
        }
    );
}

// A free call that reaches work still under the kernel lock asks for a
// retry under it; outside a free call the request is refused (the caller
// already holds what it needs). The request is consumed once.
void check_locked_retry()
{
    on_cpu(
        11,
        []
        {
            expect(!smp::request_locked_retry() && !smp::locked_retry_requested(), "a retry outside a free call");
            {
                smp::FreeSyscallScope scope;
                expect(
                    smp::request_locked_retry() && smp::locked_retry_requested(),
                    "a free call could not ask for a retry"
                );
                scope.retried();
            }
            expect(smp::free_cpus[11].free_syscalls.load() == 0, "a retried free call counted as free");
            expect(smp::take_locked_retry() && !smp::take_locked_retry(), "the retry request was not consumed once");
        }
    );
}

// The WP6 free-work evidence (OK_SMP_KERNEL, its FREE_SYSCALLS and family
// lines): a free syscall is productive while it runs, counts once, and
// counts its overlap only when another CPU was productive or finished work;
// held calls count by family, bail-outs apart (by family too), and a
// copy-on-write fault counts its family but no syscall.
void check_free_evidence()
{
    on_cpu(
        13,
        []
        {
            auto& self = smp::free_cpus[13];
            {
                const smp::FreeSyscallScope scope;
                expect(smp::in_kernel_free() && smp::productive(13), "a free syscall was not productive");
            }
            expect(
                !smp::in_kernel_free() && self.free_syscalls.load() == 1 && self.free_concurrent.load() == 0
                    && self.free_witnessed.load() == 0 && self.max_free_parallel.load() == 1,
                "a lone free syscall counted overlap"
            );
            // Another CPU productive meanwhile (a free syscall of its own) and a
            // kernel-lock stretch it finished: concurrent and witnessed.
            smp::set_cpu_mode(14, smp::mode_kernel_free);
            {
                const smp::FreeSyscallScope scope;
                smp::bkl_count_done(15);
            }
            smp::clear_cpu_mode(14, smp::mode_kernel_free);
            expect(
                self.free_syscalls.load() == 2 && self.free_concurrent.load() == 1 && self.free_witnessed.load() == 1
                    && self.max_free_parallel.load() == 2,
                "an overlapped free syscall did not count its overlap"
            );
            smp::count_syscall_family(smp::KernelFamily::futex, true, false);
            smp::count_syscall_family(smp::KernelFamily::pipe, false, false);
            smp::count_syscall_family(smp::KernelFamily::mm, false, true);
            smp::count_syscall_family(smp::KernelFamily::cow_fault, true, false, false);
            smp::count_free_syscall(smp::FreeSyscall::lseek);
            expect(
                self.free_families[static_cast<usize>(smp::KernelFamily::futex)].load() == 1
                    && self.bkl_families[static_cast<usize>(smp::KernelFamily::pipe)].load() == 1
                    && self.bkl_families[static_cast<usize>(smp::KernelFamily::mm)].load() == 0
                    && self.bail_outs.load() == 1 && self.bkl_syscalls.load() == 2
                    && self.bail_families[static_cast<usize>(smp::KernelFamily::mm)].load() == 1
                    && self.bail_families[static_cast<usize>(smp::KernelFamily::pipe)].load() == 0
                    && self.free_families[static_cast<usize>(smp::KernelFamily::cow_fault)].load() == 1
                    && self.named[static_cast<usize>(smp::FreeSyscall::lseek)].load() == 1,
                "free and held family counters"
            );
            expect(
                smp::free_syscall_names.size() == 11 && smp::free_syscall_names[0] == "getpid"
                    && smp::free_syscall_names[10] == "fdatasync" && smp::kernel_family_names.size() == 21
                    && smp::kernel_family_names[static_cast<usize>(smp::KernelFamily::unix_socket)] == "unix"
                    && smp::kernel_family_names[static_cast<usize>(smp::KernelFamily::other)] == "other",
                "free-work report names out of order"
            );
        }
    );
}

void check_entry_work()
{
    using Mode = smp::CpuTime::Mode;
    smp::CpuTime clock;
    stores = 0;
    clock.transition(Mode::system, [] { return 100; });
    expect(stores == 1, "offline transition touched a time counter");
    clock.transition(Mode::user, [] { return 110; });
    clock.transition(Mode::system, [] { return 145; });
    expect(stores == 5, "transition rewrote unrelated time counters");
    const auto sample = clock.sample([] { return 150; });
    expect(sample.user == 35 && sample.system == 15 && !sample.idle, "entry time mischarged");

    const smp::ScopedHostedCpu local(3);
    auto& record = smp::cpu_record(3);
    const auto windows = smp::evidence_cpus[3].kernel_windows.load();
    const auto generation = record.user_generation.load();
    const auto entries = record.user_entries.load();
    smp::begin_user(42, 3);
    expect(record.user_generation == generation + 1 && record.user_root == 42, "user root not published");
    smp::end_user(3);
    expect(
        record.user_generation == generation + 2 && !record.user_root && record.user_entries == entries + 1,
        "user window count"
    );
    {
        const smp::KernelWindow outer{42};
        const smp::KernelWindow inner{43};
        expect(record.kernel_window_depth == 2 && !record.kernel_root && smp::in_kernel_window(), "nested walk");
    }
    expect(
        !smp::in_kernel_window() && smp::evidence_cpus[3].kernel_windows == windows + 1,
        "nested walk republished the window"
    );
}
} // namespace

int main()
{
    check_assertions();
    check_owner_rule();
    check_bkl_and_free_mode();
    check_locked_retry();
    check_free_evidence();
    check_entry_work();
    if constexpr (smp::lock_debug_enabled)
    {
        u64 violations = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            violations += smp::lock_violation_count(cpu);
        }
        expect(violations == 0, "the model broke lock order");
    }
    std::printf(
        "OK_KERNEL_WORK scope=model mode=%s checks=%d\n",
        smp::lock_debug_enabled ? "debug" : "release",
        checks
    );
    return 0;
}

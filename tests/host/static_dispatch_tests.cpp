#include "../../src/user/runtime/dispatch_policy.hpp"
#include "ok/arch/arch.hpp"
#include "ok/sched/process.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/lock.hpp"

#include <memory>
#include <type_traits>
#include <utility>

namespace
{

using namespace ok;

template <typename Condition>
void check(Condition&& condition)
{
    if (!static_cast<bool>(condition))
    {
        __builtin_trap();
    }
}

// Exercise two genuinely different policy instantiations against the same
// scheduling mechanism. This policy deliberately chooses the newest task.
struct NewestRunnablePolicy
{
    usize selections{0};

    Result<sched::ProcessId> pick_next(sched::ConstProcessRange processes, sched::ProcessId current, smp::CpuId cpu)
    {
        ++selections;
        // Slots hand out forward, so the last visible slot is the newest
        // until the table wraps.
        for (usize i = processes.capacity(); i != 0; --i)
        {
            const auto* found = processes.at(i - 1);
            if (!found)
            {
                continue;
            }
            const auto& process = *found;
            if (process.can_run_on(cpu)
                && (process.state() == sched::ProcessState::runnable || process.pid() == current))
            {
                return process.pid();
            }
        }
        return Status::would_block("no eligible task");
    }
};

struct InvalidPolicy
{
    void pick_next();
};

static_assert(sched::SchedulerPolicy<NewestRunnablePolicy>);
static_assert(!sched::SchedulerPolicy<InvalidPolicy>);
static_assert(!std::is_polymorphic_v<sched::RoundRobinPolicy>);
static_assert(!std::is_polymorphic_v<sched::BasicScheduler<NewestRunnablePolicy>>);
static_assert(!std::is_copy_constructible_v<sched::BasicScheduler<NewestRunnablePolicy>>);
static_assert(!std::is_copy_assignable_v<sched::BasicScheduler<NewestRunnablePolicy>>);
static_assert(std::is_same_v<sched::Scheduler, sched::BasicScheduler<sched::RoundRobinPolicy>>);

struct RecordingInstructions
{
    static inline u32 calls{0};

    static u64 read_cycle_counter() noexcept
    {
        calls |= 1;
        return 42;
    }

    static void memory_fence() noexcept
    {
        calls |= 2;
    }

    static void enable_interrupts() noexcept
    {
        calls |= 4;
    }

    static void disable_interrupts() noexcept
    {
        calls |= 8;
    }

    static void halt() noexcept
    {
        calls |= 16;
    }

    static uptr save_and_disable_interrupts() noexcept
    {
        calls |= 32;
        return 0x200;
    }

    static void restore_interrupts(uptr saved) noexcept
    {
        calls |= saved == 0x200 ? 64 : 0;
    }

    static void spin_pause() noexcept
    {
        calls |= 128;
    }

    static u32 cpu_index() noexcept
    {
        calls |= 256;
        return 3;
    }
};

static_assert(arch::ArchitectureInstructions<RecordingInstructions>);

template <arch::Architecture A>
constexpr bool valid_profile()
{
    constexpr arch::ArchitectureOperations<A> operations;
    constexpr auto kernel = operations.make_kernel_context(0x1234, 0x8000);
    constexpr auto user = operations.make_user_context({0x400000, 0x9000, 7});
    static_assert(!std::is_polymorphic_v<decltype(operations)>);
    return operations.architecture() == A && operations.page_size() == 4096 && operations.name() == arch::to_string(A)
           && operations.register_count() > 0 && kernel.architecture == A && kernel.program_counter == 0x1234
           && kernel.stack_pointer == 0x8000 && kernel.mode == arch::PrivilegeMode::kernel && user.architecture == A
           && user.program_counter == 0x400000 && user.stack_pointer == 0x9000 && user.registers[0] == 7
           && user.mode == arch::PrivilegeMode::user;
}

static_assert(valid_profile<arch::Architecture::i386>());
static_assert(valid_profile<arch::Architecture::x86_64>());
static_assert(valid_profile<arch::Architecture::aarch64>());
static_assert(valid_profile<arch::Architecture::arm32>());
static_assert(valid_profile<arch::Architecture::rv64>());
static_assert(valid_profile<arch::Architecture::rv32>());
static_assert(arch::ArchitectureOperations<arch::Architecture::rv64>{}.user_transition_model() == "mret");
static_assert(arch::ArchitectureOperations<arch::Architecture::rv32>{}.user_transition_model() == "mret");
static_assert(valid_profile<arch::Architecture::loongarch64>());
static_assert(valid_profile<arch::Architecture::mips>());
static_assert(valid_profile<arch::Architecture::mips64>());
static_assert(valid_profile<arch::Architecture::ppc>());
static_assert(arch::ArchitectureOperations<arch::Architecture::mips>{}.endianness() == arch::Endianness::big);
static_assert(arch::ArchitectureOperations<arch::Architecture::x86_64>{}.endianness() == arch::Endianness::little);

void test_architecture_dispatch()
{
    arch::ArchitectureOperations<arch::Architecture::x86_64, RecordingInstructions> x86;
    arch::ArchitectureOperations<arch::Architecture::aarch64, RecordingInstructions> arm;
    check(x86.architecture() != arm.architecture());
    check(x86.read_cycle_counter() == 42);
    x86.memory_fence();
    arm.enable_interrupts();
    arm.disable_interrupts();
    arm.halt();
    arm.restore_interrupts(x86.save_and_disable_interrupts());
    x86.spin_pause();
    check(arm.cpu_index() == 3);
    check(RecordingInstructions::calls == 511);

    auto& native = arch::configured_arch_operations();
    check(native.architecture() == arch::configured_architecture());
    check(&native == &arch::arch_operations(arch::configured_architecture()));
    check(native.read_cycle_counter() != 0);
    native.memory_fence();
    const auto other = arch::configured_architecture() == arch::Architecture::x86_64 ? arch::Architecture::aarch64
                                                                                     : arch::Architecture::x86_64;
    check(arch::validate_architecture(other).code() == StatusCode::unsupported);
    check(arch::validate_architecture(arch::configured_architecture()).ok());
}

void test_reject_foreign_process_target()
{
    static sched::Scheduler process_owner;
    sched::ProcessManager processes(process_owner);
    const auto other = arch::configured_architecture() == arch::Architecture::x86_64 ? arch::Architecture::aarch64
                                                                                     : arch::Architecture::x86_64;
    check(processes.create_user_process("foreign", {}, other).status().code() == StatusCode::unsupported);
    check(processes.process_count() == 0);
    auto kernel_thread = processes.create_kernel_thread("kernel", arch::ArchOperations{}.make_kernel_context(1, 2));
    check(kernel_thread);
    check(processes.execve(kernel_thread.value(), {}, other).code() == StatusCode::unsupported);
    check(processes.find(kernel_thread.value())->leader().context.mode == arch::PrivilegeMode::kernel);
}

template <sched::SchedulerPolicy Policy>
sched::ProcessId add_task(sched::BasicScheduler<Policy>& scheduler, std::string_view name)
{
    auto created = scheduler.create_process(name, arch::ArchOperations{}.make_kernel_context(0x1000, 0x8000));
    check(created);
    check(scheduler.set_runnable(created.value()).ok());
    return created.value();
}

void test_default_policy()
{
    auto owner = std::make_unique<sched::Scheduler>();
    auto& scheduler = *owner;
    check(scheduler.configure_cpus(2).ok());
    const auto first = add_task(scheduler, "first");
    const auto second = add_task(scheduler, "second");
    check(scheduler.schedule_next().value() == first);
    check(scheduler.schedule_next().value() == second);
    check(scheduler.set_priority(first, 24).ok());
    check(scheduler.set_cpu_affinity(first, 1).ok());
    check(scheduler.schedule_next_on_cpu(0).value() == first);
    check(scheduler.schedule_next_on_cpu(1).value() == second);
    check(scheduler.current_tid(0) != scheduler.current_tid(1));
    check(scheduler.cpu_stats(0).dispatches == 3);
    check(scheduler.cpu_stats(1).dispatches == 1);
    check(scheduler.block_process(first).ok());
    check(scheduler.current_pid(0) == 0);
    check(scheduler.schedule_next_on_cpu(2).status().code() == StatusCode::invalid_argument);
}

void test_alternate_policy_and_ownership()
{
    auto original_owner = std::make_unique<sched::BasicScheduler<NewestRunnablePolicy>>();
    auto independent_owner = std::make_unique<sched::BasicScheduler<NewestRunnablePolicy>>();
    auto& original = *original_owner;
    auto& independent = *independent_owner;
    const auto first = add_task(original, "first");
    const auto second = add_task(original, "second");
    check(original.schedule_next().value() == second);
    check(original.policy().selections == 1);

    check(add_task(independent, "first") == first);
    check(add_task(independent, "second") == second);
    check(independent.schedule_next().value() == second);
    check(independent.policy().selections == 1);
    check(independent.find(first) != original.find(first));
    check(independent.find(second) != original.find(second));
    check(independent.block_process(second).ok());
    check(independent.schedule_next().value() == first);
    check(independent.policy().selections == 2);
    check(original.policy().selections == 1);
    check(original.current_pid() == second);
    check(original.find(second)->state() == sched::ProcessState::running);
    check(independent.schedule_next_on_cpu(1).status().code() == StatusCode::invalid_argument);
    check(independent.policy().selections == 2);
    check(independent.block_process(first).ok());
    check(independent.schedule_next().status().code() == StatusCode::would_block);
    check(independent.current_pid() == 0);
}

} // namespace

// Every syscall of every profile still dispatches under the big kernel lock,
// and fine locks are selected at build time: the spin lock on the profiles
// that start secondaries (scripts/test_static_dispatch.py passes
// OK_ARCH_SMP_START as xmake/arch.lua does, and OK_EXPECT_CONCURRENT_LOCKS
// from its own fixed list), an UpLock elsewhere.
#if !defined(OK_EXPECT_CONCURRENT_LOCKS)
#error "scripts/test_static_dispatch.py defines OK_EXPECT_CONCURRENT_LOCKS"
#endif
static_assert(
    smp::concurrent_locks == (OK_EXPECT_CONCURRENT_LOCKS != 0),
    "OK_ARCH_SMP_START does not match the profile's SMP start"
);
static_assert(
    std::is_same_v<smp::FineLock<smp::LockRank::task>, smp::RankedSpinLock<smp::LockRank::task>>
    == (OK_EXPECT_CONCURRENT_LOCKS != 0)
);

// A flipped row dispatches unlocked unless the build forces the lock, on
// every profile; indices past a table stay under the lock.
void test_dispatch_policy_rows()
{
    namespace policy = user::native::dispatch_policy;
    constexpr auto flipped = []
    {
        auto table = policy::all_bkl<policy::LinuxLockTable>();
        table[3] = policy::LockMode::unlocked;
        return table;
    }();
    static_assert(!policy::row_requires_bkl(flipped, 3, false));
    static_assert(policy::row_requires_bkl(flipped, 3, true));
    static_assert(policy::row_requires_bkl(flipped, 2, false));
    static_assert(policy::row_requires_bkl(flipped, flipped.size(), false));
    constexpr auto native = []
    {
        auto table = policy::all_bkl<policy::NativeLockTable>();
        table[0] = policy::LockMode::unlocked;
        return table;
    }();
    static_assert(!policy::row_requires_bkl(native, 0, false) && policy::row_requires_bkl(native, 0, true));
    // This runner builds without OK_BKL_DISPATCH_FORCED: the tables decide.
    static_assert(!policy::bkl_dispatch_forced);
    check(!policy::row_requires_bkl(flipped, 3, policy::bkl_dispatch_forced));
}

// The WP6 and WP7a rows (spec 7): exactly the converted families' rows are
// unlocked (WP7a adds the I/O families and getrandom), the same on every
// profile; every other row, and every unknown number, stays under the lock.
template <usize... Profiles>
void test_dispatch_policy_tables(std::index_sequence<Profiles...>)
{
    namespace policy = user::native::dispatch_policy;
    using O = abi::linux_user::Operation;
    using N = syscall::Number;
    static_assert(sizeof...(Profiles) == policy::profile_count);
    const auto verify = []<abi::linux_user::Profile P>()
    {
        using Lookup = policy::LinuxNumbers<P>;
        using Codec = abi::linux_user::Codec<P>;
        using Classified = abi::linux_user::ClassifiedCall<P>;
        using Desktop = abi::linux_user::DesktopCodec<P>;
        static_assert(sizeof(Lookup::operations) == 512);
        for (usize i = 0; i < policy::linux_operation_count; ++i)
        {
            const auto op = static_cast<O>(i);
            if (const auto number = Codec::syscall_number(op))
            {
                const auto decoded = Lookup::lookup(*number);
                const Classified call{*number};
                check(call.operation() == decoded && call.is(op));
                check(!Classified{(u64{1} << 32) | *number}.is(op));
                check(Codec::syscall_number(decoded) == number && decoded <= op);
                check(policy::linux_family(decoded) == policy::linux_family(op));
                check(policy::unlocked_operation<P>(*number).has_value() == policy::linux_unlocked(op));
                check(Lookup::lookup((u64{1} << 32) | *number) == O::count);
            }
        }
        check(Lookup::lookup(~u64{}) == O::count);
        check(!Classified{~u64{}}.desktop() && !Classified{~u64{}}.socket_family());
        check(Classified{Desktop::epoll_pwait}.desktop());
        check(Classified{*Codec::syscall_number(O::read)}.restart());
        check(!Classified{*Codec::syscall_number(O::getpid)}.restart());
        for (u64 index = 0; index < Lookup::operations.size(); ++index)
        {
            const auto number = Lookup::base + index;
            const auto decoded = Lookup::lookup(number);
            const Classified call{number};
            check(call.operation() == decoded && call.socket() == abi::linux_user::tcp_call<P>(number));
            check(call.batch() == abi::linux_user::batch_numbers<P>.matches(number));
            check(decoded == O::count || Codec::syscall_number(decoded) == number);
        }
    };
    (verify.template operator()<static_cast<abi::linux_user::Profile>(Profiles)>(), ...);
    for (usize operation = 0; operation < policy::linux_operation_count; ++operation)
    {
        const auto op = static_cast<O>(operation);
        check(
            ((policy::bkl_required<static_cast<abi::linux_user::Profile>(Profiles)>(op) == !policy::linux_unlocked(op))
             && ...)
        );
    }
    // The converted families and a sample of the ones that stay locked.
    for (const auto op :
         {O::getpid,
          O::gettid,
          O::clock_gettime,
          O::clock_getres_time64,
          O::read,
          O::write,
          O::pread64,
          O::pwrite64,
          O::lseek,
          O::_llseek,
          O::fsync,
          O::fdatasync,
          O::futex,
          O::futex_time64,
          O::set_tid_address,
          O::set_robust_list,
          O::get_robust_list,
          O::nanosleep,
          O::clock_nanosleep_time64,
          O::mmap,
          O::mmap2,
          O::munmap,
          O::mprotect,
          O::brk,
          O::sched_getaffinity,
          O::sched_setaffinity,
          O::getcpu,
          // WP7a: the I/O families and getrandom.
          O::openat,
          O::close,
          O::readv,
          O::writev,
          O::pipe2,
          O::poll,
          O::ppoll_time64,
          O::pselect6,
          O::ioctl,
          O::dup3,
          O::fcntl,
          O::fstat,
          O::getdents64,
          O::newfstatat,
          O::statx,
          O::renameat2,
          O::unlinkat,
          O::mkdirat,
          O::getrandom,
          // WP7b: lineage reads, the caller's own ids and thread pointer.
          O::getppid,
          O::getpgid,
          O::getpgrp,
          O::getsid,
          O::getuid,
          O::geteuid,
          O::getgid,
          O::getegid,
          O::getuid32,
          O::geteuid32,
          O::getgid32,
          O::getegid32,
          O::set_thread_area,
          O::arch_prctl,
          O::arm_set_tls,
          O::timer_settime,
          O::timer_gettime,
          O::timer_create,
          O::timer_delete,
          O::timer_getoverrun,
          O::setitimer,
          O::getitimer,
          O::alarm,
          // WP7b: the signal calls, under the signal gate.
          O::kill,
          O::tkill,
          O::tgkill,
          O::rt_sigaction,
          O::rt_sigprocmask,
          O::rt_sigreturn,
          O::rt_sigpending,
          O::rt_sigsuspend,
          O::pause,
          O::rt_sigtimedwait,
          O::rt_sigtimedwait_time64,
          O::sigaltstack})
    {
        check(policy::linux_unlocked(op));
    }
    for (const auto op :
         {O::clone,
          O::fork,
          O::execve,
          O::exit_group,
          O::wait4,
          O::waitid,
          O::preadv,
          O::pwritev,
          O::preadv2,
          O::pwritev2,
          O::clock_settime,
          O::setsid,
          O::setpgid,
          O::setuid,
          O::setresuid,
          O::getresuid,
          O::uname})
    {
        check(!policy::linux_unlocked(op));
    }
    for (const auto family :
         {smp::KernelFamily::fd,
          smp::KernelFamily::vfs,
          smp::KernelFamily::pipe,
          smp::KernelFamily::unix_socket,
          smp::KernelFamily::tty,
          smp::KernelFamily::net,
          smp::KernelFamily::poll})
    {
        check(policy::converted(family) && policy::wp7a_family(family));
    }
    check(
        policy::converted(smp::KernelFamily::signal) && !policy::converted(smp::KernelFamily::process)
        && !policy::converted(smp::KernelFamily::other) && policy::converted(smp::KernelFamily::hotplug)
    );
    // Every row of a converted family is unlocked (the OS gate's
    // BKL_FAMILIES = 0 for them assumes it): a row that stays locked, such
    // as clock_settime, names another family.
    for (usize operation = 0; operation < policy::linux_operation_count; ++operation)
    {
        const auto op = static_cast<O>(operation);
        if (policy::converted(policy::linux_family(op)))
        {
            check(policy::linux_unlocked(op));
        }
    }
    for (u64 number = 0; number < policy::native_syscall_limit; ++number)
    {
        if (policy::converted(policy::native_family(number)))
        {
            check(policy::native_unlocked(number));
        }
    }
    check(
        policy::linux_family(O::clock_settime) == smp::KernelFamily::other
        && policy::native_family(static_cast<u64>(N::clock_settime)) == smp::KernelFamily::other
    );
    check(
        policy::linux_family(O::read) == smp::KernelFamily::file_io
        && policy::linux_family(O::futex) == smp::KernelFamily::futex
        && policy::linux_family(O::set_robust_list) == smp::KernelFamily::futex
        && policy::linux_family(O::mmap2) == smp::KernelFamily::mm
        && policy::linux_family(O::getcpu) == smp::KernelFamily::affinity
        && policy::linux_family(O::kill) == smp::KernelFamily::signal
    );
    for (u64 number = 0; number < policy::native_syscall_limit + 8; ++number)
    {
        check(policy::native_bkl_required(number) == !policy::native_unlocked(number));
    }
    for (const auto number :
         {N::getpid,  N::read,      N::write,        N::lseek,         N::pread64, N::fsync,    N::mmap,
          N::brk,     N::nanosleep, N::sched_yield,  N::getcpu,        N::open,    N::close,    N::poll,
          N::pipe2,   N::socket,    N::sendto,       N::socketpair,    N::recvmsg, N::pty_pair, N::getrandom,
          N::getppid, N::getpgid,   N::getpgrp,      N::getsid,        N::getuid,  N::geteuid,  N::getgid,
          N::getegid, N::kill,      N::rt_sigaction, N::rt_sigprocmask})
    {
        check(!policy::native_bkl_required(static_cast<u64>(number)));
    }
    for (const auto number :
         {N::fork,
          N::execve,
          N::wait4,
          N::child_events,
          N::clock_settime,
          N::console_claim,
          N::load_module,
          N::mount_info,
          N::setsid,
          N::setpgid})
    {
        check(policy::native_bkl_required(static_cast<u64>(number)));
    }
    check(
        policy::native_family(static_cast<u64>(N::socket)) == smp::KernelFamily::net
        && policy::native_family(static_cast<u64>(N::socketpair)) == smp::KernelFamily::unix_socket
        && policy::native_family(static_cast<u64>(N::openat)) == smp::KernelFamily::vfs
        && policy::native_family(static_cast<u64>(N::dup3)) == smp::KernelFamily::fd
        && policy::native_family(static_cast<u64>(N::pty_pair)) == smp::KernelFamily::tty
    );
    check(policy::native_family(static_cast<u64>(N::child_events)) == smp::KernelFamily::wait);
    for (auto number : {N::job_create, N::job_fork, N::job_signal, N::job_query})
    {
        check(policy::native_family(static_cast<u64>(number)) == smp::KernelFamily::process);
        check(policy::native_bkl_required(static_cast<u64>(number)));
    }
    check(policy::native_bkl_required(u64{1} << 40));
    // A Linux number names its unlocked operation, or nothing.
    constexpr auto profile = static_cast<abi::linux_user::Profile>(0);
    using Codec = abi::linux_user::Codec<profile>;
    if (const auto number = Codec::syscall_number(O::read))
    {
        check(policy::unlocked_operation<profile>(*number) == O::read);
    }
    if (const auto number = Codec::syscall_number(O::openat))
    {
        check(
            policy::unlocked_operation<profile>(*number) == O::openat
            && policy::linux_number_family<profile>(*number) == smp::KernelFamily::vfs
        );
    }
    if (const auto number = Codec::syscall_number(O::clone))
    {
        check(
            !policy::unlocked_operation<profile>(*number)
            && policy::linux_number_family<profile>(*number) == smp::KernelFamily::process
        );
    }
}

int main()
{
    test_dispatch_policy_tables(std::make_index_sequence<user::native::dispatch_policy::profile_count>{});
    test_dispatch_policy_rows();
    test_architecture_dispatch();
    test_reject_foreign_process_target();
    test_default_policy();
    test_alternate_policy_and_ownership();
}

#pragma once

// Which syscalls the step dispatches under the big kernel lock (spec 1 and 7).
// One table per Linux profile, indexed by operation, and one for the native
// personality, indexed by syscall number. A family's rows change to
// `unlocked` in the package that takes its handlers off the lock; every other
// row requires the lock. Each row also names the call's family for the
// OK_SMP_KERNEL_*_FAMILIES evidence.
//
// Unlocked since WP6: identity (getpid, gettid) and clock reads; file I/O on
// a regular file whose provider serves concurrent I/O (read, write, pread64,
// pwrite64, lseek, fsync, fdatasync: the runtime checks the descriptor and
// sends any other one to the lock); futex, set_tid_address and the robust
// list; nanosleep and clock_nanosleep; mmap, mprotect, munmap and brk (a
// caller with sibling threads goes to the lock: see SMP_SCALING_WP6.md);
// sched_yield, getcpu and sched_{get,set}affinity of the caller's own thread.
//
// Unlocked since WP7a: every row of the I/O families (fd, vfs, pipe, unix,
// tty, net, poll) and getrandom. The runtime's route still sends a call to
// the lock (a bail-out) where its handler is not lock-safe yet: a caller
// with sibling threads, a signal mask for a wait or most continuations.
// Pipe and UNIX stream transfers can resume from the owner's retained pin.
// Ordinary console output also runs free.
//
// Unlocked since WP7b: the process family's lineage reads (getppid, getpgid,
// getpgrp, getsid: under the task table), the caller's own ids (getuid,
// geteuid, getgid, getegid and their 32-bit forms) and thread pointer
// (set_thread_area, arch_prctl, arm_set_tls); a cpuN/online write
// (hotplug, named from its descriptor: SMP_SCALING_WP7B.md); the Linux
// signal calls and native kill, under the signal gate (and the task table for
// a kill's lookups) instead of the kernel lock.
#include "ok/abi/linux_profile_data.hpp"
#include "ok/abi/linux_user.hpp"
#include "ok/core/types.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/syscall/syscall.hpp"

#include <array>
#include <optional>

namespace ok::user::native::dispatch_policy
{
namespace lu = abi::linux_user;
using Family = smp::KernelFamily;

enum class LockMode : u8
{
    bkl,      // Dispatched holding the big kernel lock.
    unlocked, // Dispatched without it; the handler takes its own locks.
};

inline constexpr usize linux_operation_count = static_cast<usize>(lu::Operation::count);
inline constexpr usize profile_count = static_cast<usize>(lu::Profile::count);
// Native syscall numbers are sparse; job_query is the highest.
inline constexpr usize native_syscall_limit = static_cast<usize>(syscall::Number::job_query) + 1;

using LinuxLockTable = std::array<LockMode, linux_operation_count>;
using NativeLockTable = std::array<LockMode, native_syscall_limit>;

template <typename Table>
[[nodiscard]] consteval Table all_bkl()
{
    Table table{};
    for (auto& mode : table)
    {
        mode = LockMode::bkl;
    }
    return table;
}

// The families whose every row is unlocked (WP6): the OS gate requires that
// none of their calls was dispatched under the lock but a bail-out. A row
// that stays locked belongs to another family (clock_settime, which also
// re-arms realtime timers, counts as `other`, spec 1).
inline constexpr std::array converted_families{
    Family::identity,
    Family::clock,
    Family::file_io,
    Family::futex,
    Family::sleep,
    Family::mm,
    Family::cow_fault,
    Family::affinity,
    Family::fd,
    Family::vfs,
    Family::pipe,
    Family::unix_socket,
    Family::tty,
    Family::net,
    Family::poll,
    Family::hotplug,
    Family::signal
};

// The I/O families WP7a converts (the OS gate requires them free on two or
// more CPUs of an SMP stress boot where the probe exercises them).
[[nodiscard]] constexpr bool wp7a_family(Family family) noexcept
{
    return family == Family::fd || family == Family::vfs || family == Family::pipe || family == Family::unix_socket
           || family == Family::tty || family == Family::net || family == Family::poll;
}

[[nodiscard]] constexpr bool converted(Family family) noexcept
{
    for (const auto each : converted_families)
    {
        if (each == family)
        {
            return true;
        }
    }
    return false;
}

// The family of a Linux operation. Descriptor calls (read, write and the
// rest) are file_io here; the runtime names their real family (pipe, tty,
// net...) from the descriptor.
[[nodiscard]] constexpr Family linux_family(lu::Operation operation) noexcept
{
    using O = lu::Operation;
    switch (operation)
    {
        case O::getpid:
        case O::gettid:
            return Family::identity;
        case O::clock_gettime:
        case O::clock_gettime32:
        case O::clock_gettime64:
        case O::clock_getres:
        case O::clock_getres_time32:
        case O::clock_getres_time64:
            return Family::clock;
        case O::read:
        case O::write:
        case O::preadv:
        case O::pwritev:
        case O::preadv2:
        case O::pwritev2:
        case O::pread64:
        case O::pwrite64:
        case O::lseek:
        case O::_llseek:
        case O::fsync:
        case O::fdatasync:
            return Family::file_io;
        case O::readv:
        case O::writev:
        case O::close:
        case O::dup:
        case O::dup2:
        case O::dup3:
        case O::fcntl:
        case O::fcntl64:
        case O::ioctl:
        case O::fstat:
        case O::fstat64:
        case O::getdents64:
        case O::umask:
        case O::ftruncate:
        case O::ftruncate64:
        case O::fadvise64:
        case O::fadvise64_64:
        case O::arm_fadvise64_64:
        case O::fallocate:
        case O::fchdir:
        case O::fchmod:
        case O::fchown:
        case O::fchown32:
        case O::fstatfs:
        case O::fstatfs64:
            return Family::fd;
        case O::openat:
        case O::open:
        case O::creat:
        case O::newfstatat:
        case O::fstatat64:
        case O::statx:
        case O::stat:
        case O::lstat:
        case O::getcwd:
        case O::chdir:
        case O::readlink:
        case O::readlinkat:
        case O::mkdir:
        case O::mkdirat:
        case O::chmod:
        case O::fchmodat:
        case O::fchmodat2:
        case O::unlink:
        case O::unlinkat:
        case O::rmdir:
        case O::rename:
        case O::renameat:
        case O::renameat2:
        case O::truncate:
        case O::truncate64:
        case O::access:
        case O::faccessat:
        case O::faccessat2:
        case O::link:
        case O::linkat:
        case O::symlink:
        case O::symlinkat:
        case O::chown:
        case O::lchown:
        case O::fchownat:
        case O::chown32:
        case O::lchown32:
        case O::statfs:
        case O::statfs64:
        case O::utimensat:
        case O::utimensat_time64:
        case O::mknod:
        case O::mknodat:
            return Family::vfs;
        case O::pipe:
        case O::pipe2:
            return Family::pipe;
        case O::poll:
        case O::ppoll:
        case O::ppoll_time64:
        case O::select:
        case O::_newselect:
        case O::pselect6:
        case O::pselect6_time64:
            return Family::poll;
        case O::futex:
        case O::futex_time64:
        case O::set_tid_address:
        case O::set_robust_list:
        case O::get_robust_list:
            return Family::futex;
        case O::nanosleep:
        case O::nanosleep_time32:
        case O::clock_nanosleep:
        case O::clock_nanosleep_time32:
        case O::clock_nanosleep_time64:
            return Family::sleep;
        case O::rt_sigaction:
        case O::rt_sigprocmask:
        case O::rt_sigreturn:
        case O::sigreturn:
        case O::pidfd_send_signal:
        case O::kill:
        case O::tkill:
        case O::tgkill:
        case O::rt_sigpending:
        case O::rt_sigsuspend:
        case O::pause:
        case O::rt_sigtimedwait:
        case O::rt_sigtimedwait_time64:
        case O::sigaltstack:
        case O::rt_sigqueueinfo:
        case O::rt_tgsigqueueinfo:
            return Family::signal;
        case O::getitimer:
        case O::setitimer:
        case O::alarm:
        case O::timer_create:
        case O::timer_settime:
        case O::timer_settime32:
        case O::timer_settime64:
        case O::timer_gettime:
        case O::timer_gettime32:
        case O::timer_gettime64:
        case O::timer_getoverrun:
        case O::timer_delete:
            return Family::timer;
        case O::mmap:
        case O::mmap2:
        case O::munmap:
        case O::madvise:
        case O::mprotect:
        case O::brk:
            return Family::mm;
        case O::exit:
        case O::exit_group:
        case O::fork:
        case O::vfork:
        case O::clone:
        case O::getpriority:
        case O::setpriority:
        case O::pidfd_open:
        case O::execveat:
        case O::execve:
        case O::getppid:
        case O::setpgid:
        case O::getpgid:
        case O::getpgrp:
        case O::setsid:
        case O::getsid:
        case O::getuid:
        case O::geteuid:
        case O::getgid:
        case O::getegid:
        case O::getuid32:
        case O::geteuid32:
        case O::getgid32:
        case O::getegid32:
        case O::setuid:
        case O::setgid:
        case O::setreuid:
        case O::setregid:
        case O::setresuid:
        case O::setresgid:
        case O::getresuid:
        case O::getresgid:
        case O::setuid32:
        case O::setgid32:
        case O::setreuid32:
        case O::setregid32:
        case O::setresuid32:
        case O::setresgid32:
        case O::getresuid32:
        case O::getresgid32:
        case O::getgroups:
        case O::setgroups:
        case O::getgroups32:
        case O::setgroups32:
        case O::set_thread_area:
        case O::arch_prctl:
        case O::arm_set_tls:
            return Family::process;
        case O::wait4:
        case O::waitid:
            return Family::wait;
        case O::sched_getaffinity:
        case O::sched_setaffinity:
        case O::getcpu:
        case O::sched_yield:
            return Family::affinity;
        default:
            return Family::other;
    }
}

// The rows WP6 takes off the lock (the same on every Linux profile; a profile
// without an operation never dispatches it).
[[nodiscard]] constexpr bool linux_unlocked(lu::Operation operation) noexcept
{
    using O = lu::Operation;
    switch (operation)
    {
        case O::getpid:
        case O::gettid:
        case O::clock_gettime:
        case O::clock_gettime32:
        case O::clock_gettime64:
        case O::clock_getres:
        case O::clock_getres_time32:
        case O::clock_getres_time64:
        case O::read:
        case O::write:
        case O::pread64:
        case O::pwrite64:
        case O::lseek:
        case O::_llseek:
        case O::fsync:
        case O::fdatasync:
        case O::futex:
        case O::futex_time64:
        case O::set_tid_address:
        case O::set_robust_list:
        case O::get_robust_list:
        case O::nanosleep:
        case O::nanosleep_time32:
        case O::clock_nanosleep:
        case O::clock_nanosleep_time32:
        case O::clock_nanosleep_time64:
        case O::mmap:
        case O::mmap2:
        case O::munmap:
        case O::madvise:
        case O::mprotect:
        case O::brk:
        case O::sched_getaffinity:
        case O::sched_setaffinity:
        case O::getcpu:
        case O::sched_yield:
        case O::getrandom:
        case O::getppid:
        case O::getpgid:
        case O::getpgrp:
        case O::getsid:
        case O::getuid:
        case O::geteuid:
        case O::getgid:
        case O::getegid:
        case O::getuid32:
        case O::geteuid32:
        case O::getgid32:
        case O::getegid32:
        case O::set_thread_area:
        case O::arch_prctl:
        case O::arm_set_tls:
        case O::rt_sigaction:
        case O::rt_sigprocmask:
        case O::rt_sigreturn:
        case O::sigreturn:
        case O::pidfd_send_signal:
        case O::kill:
        case O::tkill:
        case O::tgkill:
        case O::rt_sigpending:
        case O::rt_sigsuspend:
        case O::pause:
        case O::rt_sigtimedwait:
        case O::rt_sigtimedwait_time64:
        case O::sigaltstack:
        case O::rt_sigqueueinfo:
        case O::rt_tgsigqueueinfo:
            return true;
        default:
            return wp7a_family(linux_family(operation));
    }
}

[[nodiscard]] consteval LinuxLockTable wp6_linux_table()
{
    auto table = all_bkl<LinuxLockTable>();
    for (usize operation = 0; operation < table.size(); ++operation)
    {
        if (linux_unlocked(static_cast<lu::Operation>(operation)))
        {
            table[operation] = LockMode::unlocked;
        }
    }
    return table;
}

// The native personality's families and unlocked rows (the same families;
// native read, write, lseek, pread64 and pwrite64 run free on the files the
// runtime admits, as their Linux forms do).
[[nodiscard]] constexpr Family native_family(u64 number) noexcept
{
    using N = syscall::Number;
    if (number >= native_syscall_limit)
    {
        return Family::other;
    }
    switch (static_cast<N>(number))
    {
        case N::getpid:
        case N::gettid:
            return Family::identity;
        case N::clock_gettime:
        case N::clock_getres:
        case N::time:
        case N::gettimeofday:
            return Family::clock;
        case N::read:
        case N::write:
        case N::pread64:
        case N::pwrite64:
        case N::lseek:
        case N::fsync:
        case N::fdatasync:
            return Family::file_io;
        case N::nanosleep:
        case N::clock_nanosleep:
            return Family::sleep;
        case N::mmap:
        case N::munmap:
        case N::mprotect:
        case N::brk:
            return Family::mm;
        case N::sched_yield:
        case N::sched_getaffinity:
        case N::sched_setaffinity:
        case N::getcpu:
            return Family::affinity;
        case N::pipe:
        case N::pipe2:
            return Family::pipe;
        case N::poll:
        case N::select:
            return Family::poll;
        case N::close:
        case N::close_range:
        case N::dup:
        case N::dup2:
        case N::dup3:
        case N::fcntl:
        case N::fstat:
        case N::fstat_v2:
        case N::ioctl:
        case N::getdents:
        case N::getdents64:
        case N::readv:
        case N::writev:
        case N::ftruncate:
        case N::fchdir:
        case N::umask:
        case N::fchmod:
        case N::fchown:
        case N::memfd_create:
            return Family::fd;
        case N::open:
        case N::openat:
        case N::creat:
        case N::stat:
        case N::lstat:
        case N::newfstatat:
        case N::newfstatat_v2:
        case N::rename:
        case N::renameat:
        case N::renameat2:
        case N::link:
        case N::linkat:
        case N::symlink:
        case N::symlinkat:
        case N::readlink:
        case N::readlinkat:
        case N::mkdir:
        case N::mkdirat:
        case N::unlink:
        case N::unlinkat:
        case N::rmdir:
        case N::chdir:
        case N::getcwd:
        case N::access:
        case N::faccessat:
        case N::faccessat2:
        case N::truncate:
        case N::chmod:
        case N::chown:
        case N::fchmodat:
        case N::fchownat:
            return Family::vfs;
        case N::socketpair:
        case N::sendmsg:
        case N::recvmsg:
            return Family::unix_socket;
        case N::socket:
        case N::connect:
        case N::accept:
        case N::accept4:
        case N::sendto:
        case N::recvfrom:
        case N::shutdown:
        case N::bind:
        case N::listen:
        case N::getsockname:
        case N::getpeername:
        case N::getsockopt:
            return Family::net;
        case N::pty_pair:
            return Family::tty;
        case N::child_events:
        case N::wait4:
            return Family::wait;
        case N::exit:
        case N::exit_group:
        case N::job_create:
        case N::job_fork:
        case N::job_signal:
        case N::job_query:
        case N::fork:
        case N::execve:
        case N::getppid:
        case N::setpgid:
        case N::getpgid:
        case N::getpgrp:
        case N::getsid:
        case N::setsid:
        case N::getuid:
        case N::getgid:
        case N::geteuid:
        case N::getegid:
            return Family::process;
        case N::kill:
        case N::rt_sigaction:
        case N::rt_sigprocmask:
            return Family::signal;
        default:
            return Family::other;
    }
}

[[nodiscard]] constexpr bool native_unlocked(u64 number) noexcept
{
    using N = syscall::Number;
    if (number >= native_syscall_limit)
    {
        return false;
    }
    switch (static_cast<N>(number))
    {
        case N::getpid:
        case N::gettid:
        case N::clock_gettime:
        case N::clock_getres:
        case N::time:
        case N::gettimeofday:
        case N::read:
        case N::write:
        case N::pread64:
        case N::pwrite64:
        case N::lseek:
        case N::fsync:
        case N::fdatasync:
        case N::nanosleep:
        case N::clock_nanosleep:
        case N::mmap:
        case N::munmap:
        case N::mprotect:
        case N::brk:
        case N::sched_yield:
        case N::sched_getaffinity:
        case N::sched_setaffinity:
        case N::getcpu:
        case N::getrandom:
        case N::getppid:
        case N::getpgid:
        case N::getpgrp:
        case N::getsid:
        case N::getuid:
        case N::getgid:
        case N::geteuid:
        case N::getegid:
        case N::kill:
        case N::rt_sigaction:
        case N::rt_sigprocmask:
            return true;
        default:
            return wp7a_family(native_family(number));
    }
}

[[nodiscard]] consteval NativeLockTable wp6_native_table()
{
    auto table = all_bkl<NativeLockTable>();
    for (usize number = 0; number < table.size(); ++number)
    {
        if (native_unlocked(number))
        {
            table[number] = LockMode::unlocked;
        }
    }
    return table;
}

template <lu::Profile P>
inline constexpr LinuxLockTable linux_lock_modes = wp6_linux_table();
inline constexpr NativeLockTable native_lock_modes = wp6_native_table();

// The smp_unlocked=n arm and the private futex peer fixture force the lock
// on every row, on every profile (xmake/arch.lua add_ok_smp_unlocked
// defines OK_BKL_DISPATCH_FORCED), and run the whole
// step under it. Every other build, UP profiles included, follows the tables.
#if defined(OK_BKL_DISPATCH_FORCED)
inline constexpr bool bkl_dispatch_forced = true;
#else
inline constexpr bool bkl_dispatch_forced = false;
#endif

// One row of a table; indices past its end stay under the lock.
template <typename Table>
[[nodiscard]] constexpr bool row_requires_bkl(const Table& table, usize index, bool forced) noexcept
{
    return forced || index >= table.size() || table[index] == LockMode::bkl;
}

template <lu::Profile P>
[[nodiscard]] constexpr bool bkl_required(lu::Operation operation) noexcept
{
    return row_requires_bkl(linux_lock_modes<P>, static_cast<usize>(operation), bkl_dispatch_forced);
}

// Unknown numbers stay under the lock.
[[nodiscard]] constexpr bool native_bkl_required(u64 number) noexcept
{
    return number >= native_syscall_limit
           || row_requires_bkl(native_lock_modes, static_cast<usize>(number), bkl_dispatch_forced);
}

// A Linux number's operation, among the operations the profile numbers.
// The unlocked rows are few: a linear scan over them alone decides a call.
template <lu::Profile P>
struct LinuxRow
{
    u64 number{};
    lu::Operation operation{};
};

template <lu::Profile P>
[[nodiscard]] consteval usize unlocked_row_count()
{
    usize count = 0;
    for (usize operation = 0; operation < linux_operation_count; ++operation)
    {
        if (linux_unlocked(static_cast<lu::Operation>(operation))
            && lu::Codec<P>::syscall_number(static_cast<lu::Operation>(operation)))
        {
            ++count;
        }
    }
    return count;
}

template <lu::Profile P>
[[nodiscard]] consteval auto unlocked_rows()
{
    std::array<LinuxRow<P>, unlocked_row_count<P>()> rows{};
    usize next = 0;
    for (usize operation = 0; operation < linux_operation_count; ++operation)
    {
        const auto op = static_cast<lu::Operation>(operation);
        if (const auto number = lu::Codec<P>::syscall_number(op); linux_unlocked(op) && number)
        {
            rows[next++] = {static_cast<u64>(*number), op};
        }
    }
    return rows;
}

template <lu::Profile P>
inline constexpr auto linux_unlocked_rows = unlocked_rows<P>();

// The operation of an unlocked row that `number` names, if any.
template <lu::Profile P>
[[nodiscard]] constexpr std::optional<lu::Operation> unlocked_operation(u64 number) noexcept
{
    for (const auto& row : linux_unlocked_rows<P>)
    {
        if (row.number == number)
        {
            return row.operation;
        }
    }
    return std::nullopt;
}

// The family of any Linux number (for the held-call evidence).
template <lu::Profile P>
[[nodiscard]] constexpr Family linux_number_family(u64 number) noexcept
{
    for (usize operation = 0; operation < linux_operation_count; ++operation)
    {
        const auto op = static_cast<lu::Operation>(operation);
        if (const auto expected = lu::Codec<P>::syscall_number(op); expected && static_cast<u64>(*expected) == number)
        {
            return linux_family(op);
        }
    }
    return Family::other;
}

} // namespace ok::user::native::dispatch_policy

#pragma once

#include "ok/abi/linux_access_call.hpp"
#include "ok/abi/linux_chmod_call.hpp"
#include "ok/abi/linux_console_ioctl.hpp"
#include "ok/abi/linux_desktop.hpp"
#include "ok/abi/linux_directory.hpp"
#include "ok/abi/linux_dispatch.hpp"
#include "ok/abi/linux_memfd.hpp"
#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_open.hpp"
#include "ok/abi/linux_pipe.hpp"
#include "ok/abi/linux_poll.hpp"
#include "ok/abi/linux_rlimit.hpp"
#include "ok/abi/linux_seek.hpp"
#include "ok/abi/linux_select.hpp"
#include "ok/abi/linux_sleep.hpp"
#include "ok/abi/linux_socketpair.hpp"
#include "ok/abi/linux_stat_call.hpp"
#include "ok/abi/linux_sysv.hpp"
#include "ok/abi/linux_timer.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/abi/linux_usage.hpp"
#include "ok/arch/clock.hpp"
#include "ok/core/kernel.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/time/public_clock.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/clock_set.hpp"
#include "ok/user/console_control_dispatch.hpp"
#include "ok/user/cpu_control.hpp"
#include "ok/user/linux_clone.hpp"
#include "ok/user/linux_credentials.hpp"
#include "ok/user/linux_desktop.hpp"
#include "ok/user/linux_file_io.hpp"
#include "ok/user/linux_interface_ioctl.hpp"
#include "ok/user/linux_record_lock.hpp"
#include "ok/user/linux_robust.hpp"
#include "ok/user/linux_route_dump.hpp"
#include "ok/user/linux_scheduling.hpp"
#include "ok/user/native_child_wait.hpp"
#include "ok/user/native_futex.hpp"
#include "ok/user/native_owned_stat_request.hpp"
#include "ok/user/native_select.hpp"
#include "ok/user/native_shared_files.hpp"
#include "ok/user/native_signal_info.hpp"
#include "ok/user/native_signal_mask.hpp"
#include "ok/user/native_sleep.hpp"
#include "ok/user/uaccess.hpp"
#include "ok/user/unix_message.hpp"
#include "ok/user/unix_pathname.hpp"
#include "ok/user/unix_pathname_operation.hpp"
#include "ok/user/unix_pathname_wait.hpp"

#include <array>
#include <utility>

namespace ok::user::native
{
inline namespace runtime_detail
{
std::optional<i64> sysv_resume(Kernel&, sched::ProcessControlBlock&, abi::linux_user::SysvWire);
i64 sysv_call(
    Kernel&,
    sched::ProcessControlBlock&,
    abi::linux_user::SysvWire,
    abi::linux_user::Operation,
    std::array<u64, 6>,
    bool&
);
void queue_pipe_sigpipe(Kernel& kernel, sched::ProcessControlBlock& process, sched::ThreadId tid);
void cpu_limit_changed(Kernel& kernel, sched::ProcessControlBlock& process);
Status native_msync(sched::ProcessResources& resources, uptr address, usize length, uptr flags);
} // namespace runtime_detail
} // namespace ok::user::native

namespace ok::user::linux_bootstrap
{
namespace lu = abi::linux_user;
namespace hw = arch::execution;

using uaccess::copy_pathname;

// Zero is invalid. The internal flags always use the native numbering.
template <lu::Profile Profile>
[[nodiscard]] constexpr uptr mmap_flags(u64 flags)
{
    constexpr bool mips = Profile == lu::Profile::mips || Profile == lu::Profile::mips64;
    constexpr bool ppc = Profile == lu::Profile::ppc;
    constexpr u64 anonymous = mips ? 0x800 : 0x20;
    constexpr u64 fixed = 0x10, noreserve = mips ? 0x400 : ppc ? 0x40 : 0x4000;
    constexpr u64 populate = mips ? 0x10000 : 0x8000, nonblock = mips ? 0x20000 : 0x10000;
    constexpr u64 locked = mips ? 0x8000 : ppc ? 0x80 : 0x2000;
    constexpr u64 stack = mips ? 0x40000 : 0x20000;
    constexpr u64 legacy = mips ? 0x6000 : 0x1800; // DENYWRITE and EXECUTABLE
    constexpr u64 noreplace = native::linux_map_fixed_noreplace;
    const auto type = flags & 3;
    // Only the initial stack has a growth owner and a guard gap.
    if ((type != 1 && type != 2)
        || (flags & ~(3 | anonymous | fixed | noreserve | populate | nonblock | locked | stack | legacy | noreplace)))
    {
        return 0;
    }
    return (type == 1 ? OK_MAP_SHARED : OK_MAP_PRIVATE) | (flags & anonymous ? OK_MAP_ANONYMOUS : 0)
           | (flags & fixed ? OK_MAP_FIXED : 0) | (flags & noreplace) | (flags & locked ? native::linux_map_locked : 0)
           | ((flags & (populate | nonblock)) == populate ? OK_MAP_POPULATE : 0);
}

inline bool cpu_clock(u32 clock)
{
    return clock == 2 || clock == 3 || (clock >> 31);
}

struct CpuClock
{
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    bool user_only{};

    std::optional<u64> sample(sched::SchedulerState& scheduler) const
    {
        return pid ? scheduler.cpu_clock_ns(pid, tid, user_only) : std::nullopt;
    }
};

// Resolve "self" at creation. Later reads or dequeues can run on a different thread.
inline CpuClock cpu_target(sched::ProcessId pid, sched::ThreadId caller, u32 clock)
{
    const bool named = clock >> 31;
    const u32 which = named ? clock & 3 : 2;
    if (!cpu_clock(clock) || which == 3)
    {
        return {};
    }
    const bool thread = named ? clock & 4 : clock == 3;
    const auto id = named ? ~clock >> 3 : 0;
    if (thread)
    {
        return caller ? CpuClock{pid, id ? id : caller, which == 1} : CpuClock{};
    }
    return {id ? id : pid, 0, which == 1};
}

inline std::optional<u64> cpu_time(
    sched::SchedulerState& scheduler,
    sched::ProcessId pid,
    u32 clock,
    bool sleep = false
)
{
    const bool thread = (clock >> 31) ? clock & 4 : clock == 3;
    const auto* current = thread ? scheduler.current_thread() : nullptr;
    const auto target = cpu_target(pid, current ? current->tid : 0, clock);
    if (sleep && current && target.tid == current->tid)
    {
        return {};
    }
    return target.sample(scheduler);
}

// A CPU clock may stand still, and an absolute TAI deadline follows wall
// clock adjustments. Monotonic expiry only requests another sample.
inline u64 clock_review(u64 now, u64 remaining)
{
    const u64 delay = remaining < 1000000 ? 1000000 : remaining > 10000000 ? 10000000 : remaining;
    return now < lu::ktime_maximum - delay ? now + delay : lu::ktime_maximum;
}

inline std::optional<u64> sleep_sample(sched::SchedulerState& scheduler, sched::ProcessId pid, u32 clock)
{
    if (clock != 11)
    {
        return cpu_time(scheduler, pid, clock, true);
    }
    const auto wall = time::public_clock(0);
    if (!wall)
    {
        return {};
    }
    return wall.value().seconds < 0
               ? 0
               : lu::linux_sleep_deadline(0, {wall.value().seconds, wall.value().nanoseconds}, true);
}

// Only the captured frame identifies the clock. Never reread the request.
inline u32 review_clock(const hw::UserFrame& frame)
{
    const auto call = lu::ConfiguredNativeBridge::decode_call(frame, 2);
    if (call)
    {
        const auto op = lu::ClassifiedCall<lu::configured_native_profile()>{call.value().number}.operation();
        if (op == lu::Operation::clock_nanosleep || op == lu::Operation::clock_nanosleep_time32
            || op == lu::Operation::clock_nanosleep_time64)
        {
            const u32 clock = static_cast<u32>(call.value().arguments[0]);
            if (cpu_clock(clock) || (clock == 11 && (call.value().arguments[1] & 1)))
            {
                return clock;
            }
        }
    }
    return 1;
}

inline i64 linux_priority(
    Kernel& kernel,
    sched::ProcessControlBlock& caller,
    bool set,
    u32 which,
    u32 who,
    i32 requested
)
{
    if (which > 2)
    {
        return -22;
    }
    auto& scheduler = kernel.scheduler();
    const auto uid = caller.credentials().euid;
    if (!who)
    {
        who = which == 0 ? kernel.posix().gettid() : which == 1 ? caller.process_group_id() : caller.credentials().uid;
    }
    const i32 value = requested < -20 ? -20 : requested > 19 ? 19 : requested;
    i32 best = 20;
    i32 failure = 0;
    for (auto& process : scheduler.processes())
    {
        auto pin = scheduler.pin(process.pid());
        if (!pin)
        {
            continue;
        }
        const sched::TaskGuard task{*pin.slot()};
        if ((which == 1 && pin->process_group_id() != who) || (which == 2 && pin->credentials().uid != who))
        {
            continue;
        }
        for (auto& thread : pin->thread_records())
        {
            if (thread.slot_state != sched::ThreadSlotState::live || (which == 0 && thread.tid != who))
            {
                continue;
            }
            if (thread.nice < best)
            {
                best = thread.nice;
            }
            if (!set)
            {
                continue;
            }
            if (uid && uid != pin->credentials().uid && uid != pin->credentials().euid)
            {
                failure = -1;
            }
            else if (uid && value < thread.nice)
            {
                failure = -13;
            }
            else if (thread.nice != value)
            {
                thread.nice = static_cast<i8>(value);
                scheduler.post_group_work(*pin.get());
            }
        }
    }
    if (best == 20)
    {
        return -3;
    }
    return set ? failure : 20 - best;
}

// Linux struct utsname: six NUL-padded 65-byte fields on every profile. The
// personality reports the Linux ABI the adapter follows (6.13).
template <lu::Profile Profile>
i64 linux_uname(Kernel& kernel, const hw::AddressSpace& space, uptr output)
{
    constexpr std::string_view machine = Profile == lu::Profile::i386          ? "i686"
                                         : Profile == lu::Profile::x86_64      ? "x86_64"
                                         : Profile == lu::Profile::aarch64     ? "aarch64"
                                         : Profile == lu::Profile::arm32       ? "armv7l"
                                         : Profile == lu::Profile::rv64        ? "riscv64"
                                         : Profile == lu::Profile::rv32        ? "riscv32"
                                         : Profile == lu::Profile::loongarch64 ? "loongarch64"
                                         : Profile == lu::Profile::mips        ? "mips"
                                         : Profile == lu::Profile::mips64      ? "mips64"
                                                                               : "ppc";
    std::array<char, 6 * 65> bytes{};
    const auto put = [&](usize field, std::string_view text)
    {
        for (usize i = 0; i < text.size() && i < 64; ++i)
        {
            bytes[field * 65 + i] = text[i];
        }
    };

    put(0, "Linux");
    put(1, kernel.posix().hostname());
    put(2, "6.13.0-obfuscation");
    put(3, "#1 ObfuscationKernel");
    put(4, machine);
    put(5, "(none)");
    return uaccess::copy_to_user(space, output, bytes.data(), bytes.size()) ? 0 : -14;
}

// Linux struct sysinfo with this profile's word: memory from the discovered
// frames, no swap or high memory, 16 fractional bits for load averages.
template <lu::Profile Profile>
i64 linux_sysinfo(Kernel& kernel, const hw::AddressSpace& space, uptr output)
{
    using Codec = lu::Codec<Profile>;
    constexpr usize word = Codec::profile.word_bytes;
    std::array<u8, word == 8 ? 112 : 64> bytes{};
    const auto put = [&](usize at, u64 value, usize width)
    {
        for (usize i = 0; i < width; ++i)
        {
            bytes[at + (Codec::profile.big_endian ? width - 1 - i : i)] = static_cast<u8>(value >> (8 * i));
        }
    };
    const auto info = kernel.posix().system_info();
    const auto& frames = kernel.memory().frames();
    u64 total = static_cast<u64>(frames.total_frames()) * hw::page_size;
    u64 free = static_cast<u64>(frames.free_frames()) * hw::page_size;
    u32 unit = 1;
    if constexpr (word == 4)
    {
        if (total > 0xffffffffULL)
        {
            unit = hw::page_size;
            total /= unit;
            free /= unit;
        }
    }
    put(0, static_cast<u64>(info.uptime), word);
    auto& scheduler = kernel.scheduler();
    scheduler.sample_load(scheduler.accounting_now());
    const auto load = scheduler.load_average();
    for (usize i = 0; i < load.size(); ++i)
    {
        put((i + 1) * word, (u64{load[i]} << 16) / 100, word);
    }
    put(4 * word, total, word);
    put(5 * word, free, word);
    put(10 * word, info.process_count, 2);
    put(word == 8 ? 104 : 52, unit, 4);
    return uaccess::copy_to_user(space, output, bytes.data(), bytes.size()) ? 0 : -14;
}

// The target may be named by any live thread in the group.
template <lu::Profile Profile>
i64 linux_resource_limit(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const hw::AddressSpace& space,
    lu::Operation operation,
    const std::array<u64, 6>& a
)
{
    using Limits = lu::ResourceLimitCodec<Profile>;
    using Operation = lu::Operation;
    const bool wide = operation == Operation::prlimit64;
    const auto caller = static_cast<i32>(a[0]);
    const auto resource = Limits::common(static_cast<u32>(wide ? a[1] : a[0]));
    const auto input = static_cast<uptr>(wide ? a[2] : operation == Operation::setrlimit ? a[1] : 0);
    const auto output = static_cast<uptr>(wide ? a[3] : operation == Operation::setrlimit ? 0 : a[1]);
    std::array<u8, Limits::wide_bytes> bytes{};
    const std::span<u8> record{bytes.data(), wide ? Limits::wide_bytes : Limits::legacy_bytes};
    sched::ResourceLimit requested{};
    if (input || operation == Operation::setrlimit)
    {
        if (!uaccess::copy_from_user(space, record.data(), input, record.size()))
        {
            return -14;
        }
        requested = Limits::decode(record);
    }
    auto* target = &process;
    if (wide && caller && static_cast<u64>(caller) != process.pid())
    {
        auto* thread = kernel.scheduler().find_thread_by_tid(static_cast<sched::ThreadId>(caller));
        target = thread ? kernel.scheduler().find(thread->owner) : nullptr;
        if (!target)
        {
            return -3;
        }
        const auto& acred = process.credentials();
        const auto& bcred = target->credentials();
        if (target != &process && acred.euid
            && (acred.uid != bcred.uid || acred.uid != bcred.euid || acred.uid != bcred.suid || acred.gid != bcred.gid
                || acred.gid != bcred.egid || acred.gid != bcred.sgid))
        {
            return -1;
        }
    }
    if (!resource)
    {
        return -22;
    }
    auto& limit = target->resources().limits.linux_limit(*resource);
    const auto saved = limit;
    if (input)
    {
        if (auto changed = sched::change_limit(target->resources(), limit, requested, process.credentials().euid == 0);
            changed)
        {
            return changed;
        }
#if defined(OK_NATIVE_SIGNAL_RUNTIME)
        if (*resource == 0)
        {
            native::cpu_limit_changed(kernel, *target);
        }
#endif
    }
    if (output || !(wide || input))
    {
        // Where both word calls exist, getrlimit is the old one.
        const bool old =
            operation == Operation::getrlimit && lu::Codec<Profile>::syscall_number(Operation::ugetrlimit).has_value();
        using Call = typename Limits::Call;
        Limits::encode(record, saved, wide ? Call::wide : old ? Call::old_word : Call::word);
        if (!uaccess::copy_to_user(space, output, record.data(), record.size()))
        {
            return -14;
        }
    }
    return 0;
}

// chown, lchown, fchown, their 32-bit-ID variants and fchownat. An ID of -1
// keeps the current one; profiles with chown32 keep 16-bit legacy calls.
template <lu::Profile Profile>
i64 linux_chown(Kernel& kernel, const hw::AddressSpace& space, u64 number, const std::array<u64, 6>& a)
{
    using Codec = lu::Codec<Profile>;
    using O = lu::Operation;
    const auto is = [&](O operation)
    {
        const auto expected = Codec::syscall_number(operation);
        return expected && number == *expected;
    };
    const bool legacy =
        Codec::syscall_number(O::chown32).has_value() && (is(O::chown) || is(O::lchown) || is(O::fchown));
    const bool by_fd = is(O::fchown) || is(O::fchown32), at = is(O::fchownat);
    const u32 flags = at ? static_cast<u32>(a[4]) : (is(O::lchown) || is(O::lchown32)) ? posix::at_SYMLINK_NOFOLLOW : 0;
    if (flags & ~(posix::at_SYMLINK_NOFOLLOW | posix::at_EMPTY_PATH))
    {
        return -22;
    }
    const auto id = [&](u64 value)
    {
        const u32 raw = static_cast<u32>(value);
        return legacy ? (static_cast<u16>(raw) == 0xffff ? ~u32{0} : u32{static_cast<u16>(raw)}) : raw;
    };
    const usize ids = at ? 2 : 1;
    u32 uid = id(a[ids]), gid = id(a[ids + 1]);
    const i32 fd = static_cast<i32>(static_cast<u32>(a[0]));
    const i32 dirfd = at ? fd : posix::at_FDCWD;
    PathString path;
    if (!by_fd)
    {
        if (auto status = copy_pathname(space, static_cast<uptr>(a[at ? 1 : 0]), path); !status.ok())
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
    }
    if (uid == ~u32{0} || gid == ~u32{0})
    {
        auto current = by_fd ? kernel.posix().fstat(fd) : kernel.posix().statat(dirfd, path.view(), flags);
        if (!current)
        {
            return -syscall::ErrnoMapper::errno_for(current.status());
        }
        if (uid == ~u32{0})
        {
            uid = current.value().uid;
        }
        if (gid == ~u32{0})
        {
            gid = current.value().gid;
        }
    }
    const auto result = by_fd ? kernel.posix().change_owner_fd(fd, uid, gid)
                              : kernel.posix().change_owner_at(dirfd, path.view(), uid, gid, flags);
    switch (result.kind())
    {
        case fs::ModeChangeResult::Kind::applied:
            return 0;
        case fs::ModeChangeResult::Kind::read_only:
            return -30;
        case fs::ModeChangeResult::Kind::unavailable:
            return -95;
        case fs::ModeChangeResult::Kind::failed:
            break;
    }
    return -syscall::ErrnoMapper::errno_for(result.status());
}

// utimensat and utimensat_time64: a NULL path names the descriptor, a NULL
// times pointer means now for both, and UTIME_NOW/UTIME_OMIT select per field.
template <lu::Profile Profile>
i64 linux_utimensat(Kernel& kernel, const hw::AddressSpace& space, const std::array<u64, 6>& a, bool time64)
{
    using Codec = lu::Codec<Profile>;
    constexpr usize word = Codec::profile.word_bytes;
    constexpr u64 utime_now = (u64{1} << 30) - 1, utime_omit = (u64{1} << 30) - 2;
    const i32 dirfd = static_cast<i32>(static_cast<u32>(a[0]));
    const u32 flags = static_cast<u32>(a[3]);
    std::array<fs::TimestampChange, 2> times{};
    times[0].kind = times[1].kind = fs::TimestampChange::Kind::now;
    if (a[2])
    {
        // time64 records are two 64-bit words; time32 records two native words.
        const usize field = time64 ? 8 : word, record = 2 * field;
        std::array<u8, 32> bytes{};
        if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[2]), 2 * record))
        {
            return -14;
        }
        const auto get = [&](usize at)
        {
            u64 value{};
            for (usize i = 0; i < field; ++i)
            {
                value |= u64{bytes[at + i]} << (8 * (Codec::profile.big_endian ? field - 1 - i : i));
            }
            return value;
        };
        for (usize i = 0; i < 2; ++i)
        {
            const u64 raw_seconds = get(i * record);
            // A 32-bit kernel reads only the low half of a time64 tv_nsec.
            const u64 nanoseconds = word == 4 ? get(i * record + field) & 0xffffffffULL : get(i * record + field);
            if (nanoseconds == utime_omit)
            {
                times[i].kind = fs::TimestampChange::Kind::omit;
            }
            else if (nanoseconds == utime_now)
            {
                times[i].kind = fs::TimestampChange::Kind::now;
            }
            else
            {
                const i64 seconds = field == 8 ? static_cast<i64>(raw_seconds)
                                               : static_cast<i64>(static_cast<i32>(static_cast<u32>(raw_seconds)));
                times[i] = {
                    fs::TimestampChange::Kind::value,
                    seconds,
                    nanoseconds >= 1000000000ULL ? 1000000000u : static_cast<u32>(nanoseconds)
                };
            }
        }
    }
    // Two omitted fields need neither an accessible pathname nor an fd.
    if (times[0].kind == fs::TimestampChange::Kind::omit && times[1].kind == fs::TimestampChange::Kind::omit)
    {
        return 0;
    }
    const bool descriptor = !a[1] && dirfd != posix::at_FDCWD;
    if (flags & (descriptor ? ~0u : ~(posix::at_EMPTY_PATH | posix::at_SYMLINK_NOFOLLOW)))
    {
        return -22;
    }
    if (!a[1] && !descriptor)
    {
        return -14;
    }
    PathString path;
    if (a[1])
    {
        if (auto status = copy_pathname(space, static_cast<uptr>(a[1]), path); !status.ok())
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
        if (path.view().empty() && !(flags & posix::at_EMPTY_PATH))
        {
            return -2;
        }
    }
    const auto status = kernel.posix().utimensat(dirfd, path.view(), times[0], times[1], flags);
    return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
}

// ILP32 also has an older record with word-sized counters.
template <lu::Profile Profile>
i64 linux_statfs(Kernel& kernel, const hw::AddressSpace& space, bool by_fd, bool sized, const std::array<u64, 6>& a)
{
    using Codec = lu::Codec<Profile>;

    struct Field
    {
        usize at, width;
    };

    struct Layout
    {
        Field type, bsize, blocks, bfree, bavail, files, ffree, namelen, frsize, flags;
        usize size;
    };

    const Layout layout =
        !sized && Codec::profile.word_bytes == 4
            ? (Profile == lu::Profile::mips
                   ? Layout{{0, 4}, {4, 4}, {12, 4}, {16, 4}, {28, 4}, {20, 4}, {24, 4}, {40, 4}, {8, 4}, {44, 4}, 68}
                   : Layout{{0, 4}, {4, 4}, {8, 4}, {12, 4}, {16, 4}, {20, 4}, {24, 4}, {36, 4}, {40, 4}, {44, 4}, 64})
        : Profile == lu::Profile::mips64
            ? Layout{{0, 8}, {8, 8}, {24, 8}, {32, 8}, {56, 8}, {40, 8}, {48, 8}, {72, 8}, {16, 8}, {80, 8}, 128}
        : Profile == lu::Profile::mips
            ? Layout{{0, 4}, {4, 4}, {16, 8}, {24, 8}, {48, 8}, {32, 8}, {40, 8}, {64, 4}, {8, 4}, {68, 4}, 96}
        : Codec::profile.word_bytes == 8
            ? Layout{{0, 8}, {8, 8}, {16, 8}, {24, 8}, {32, 8}, {40, 8}, {48, 8}, {64, 8}, {72, 8}, {80, 8}, 120}
            : Layout{
                  {0, 4},
                  {4, 4},
                  {8, 8},
                  {16, 8},
                  {24, 8},
                  {32, 8},
                  {40, 8},
                  {56, 4},
                  {60, 4},
                  {64, 4},
                  Profile == lu::Profile::i386 || Profile == lu::Profile::arm32 ? 84 : 88
              };
    const uptr output = static_cast<uptr>(a[sized ? 2 : 1]);
    // The arm kernel accepts musl's 8-aligned 88-byte record for its packed 84 bytes.
    if (sized && a[1] != layout.size && !(Profile == lu::Profile::arm32 && a[1] == 88))
    {
        return -22;
    }
    PathString path;
    if (!by_fd)
    {
        if (auto status = copy_pathname(space, static_cast<uptr>(a[0]), path); !status.ok())
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
    }
    auto statistics =
        kernel.posix().statfs(by_fd ? static_cast<i32>(static_cast<u32>(a[0])) : posix::at_FDCWD, path.view());
    if (!statistics)
    {
        return -syscall::ErrnoMapper::errno_for(statistics.status());
    }
    const auto& value = statistics.value();
    std::array<u8, 128> bytes{};
    bool fits = true;
    const auto put = [&](Field field, u64 data)
    {
        if (field.width == 4 && data > 0xffffffffULL)
        {
            fits = false;
        }
        for (usize i = 0; i < field.width; ++i)
        {
            bytes[field.at + (Codec::profile.big_endian ? field.width - 1 - i : i)] = static_cast<u8>(data >> (8 * i));
        }
    };
    constexpr u64 st_valid = 0x20, st_rdonly = 1;
    put(layout.type, value.type);
    put(layout.bsize, value.block_size);
    put(layout.blocks, value.blocks);
    put(layout.bfree, value.free_blocks);
    put(layout.bavail, value.available_blocks);
    put(layout.files, value.files);
    put(layout.ffree, value.free_files);
    put(layout.namelen, value.name_max);
    put(layout.frsize, value.block_size);
    put(layout.flags, st_valid | (value.read_only ? st_rdonly : 0));
    if (!fits)
    {
        return -75;
    }
    return uaccess::copy_to_user(space, output, bytes.data(), layout.size) ? 0 : -14;
}

// The stack a vfork-style clone gives its child, per calling CPU. The native
// runtime's fork takes it and writes the child's stack pointer before it
// publishes the child: a published child is runnable, and since the step
// picks without the big kernel lock another CPU may start it at once, which
// must not happen on the parent's stack (take_vfork_stack).
inline constinit std::array<uptr, smp::max_cpus> vfork_stacks{};
inline constinit std::array<bool, smp::max_cpus> vfork_requests{};

[[nodiscard]] inline bool take_vfork_request() noexcept
{
    const auto cpu = smp::current_cpu();
    return cpu < smp::max_cpus && std::exchange(vfork_requests[cpu], false);
}

[[nodiscard]] inline uptr take_vfork_stack() noexcept
{
    const auto cpu = smp::current_cpu();
    return cpu < smp::max_cpus ? std::exchange(vfork_stacks[cpu], uptr{0}) : 0;
}

// The native runtime consumes both fields before publishing the borrower.
// A hosted callback that only models fork gets the stack written here.
template <lu::Profile Profile, typename Fork>
i64 linux_vfork(Kernel& kernel, sched::ProcessId, uptr stack, Fork&& fork, bool borrow = true)
{
    const auto cpu = smp::current_cpu();
    if (cpu < smp::max_cpus)
    {
        vfork_stacks[cpu] = stack;
        vfork_requests[cpu] = borrow;
    }
    const i64 child = fork();
    static_cast<void>(take_vfork_request());
    const uptr pending = take_vfork_stack();
    if (child <= 0 || !stack || !pending)
    {
        return child;
    }
    auto* thread =
        kernel.scheduler().find_thread(static_cast<sched::ProcessId>(child), static_cast<sched::ThreadId>(child));
    if (thread)
    {
        lu::NativeBridge<Profile>::set_stack_pointer(thread->native_frame, stack);
    }
    return child;
}

// The native callback is statically bound to the existing checked user-copy
// boundary. This adapter does not duplicate file/VM implementation or guess
// unsupported Linux syscall signatures. Integration must select it per image.
template <
    lu::Profile Profile,
    auto OffsetCall = nullptr,
    typename FileCalls = void,
    typename NativeCall,
    typename PrepareThread = RejectThreadPreparation>
i64 dispatch(
    Kernel& kernel,
    sched::ProcessId pid,
    hw::UserFrame& frame,
    bool& complete,
    NativeCall&& native,
    PrepareThread&& prepare = {},
    lu::ClassifiedCall<Profile> classified = {}
)
{
    using Bridge = lu::NativeBridge<Profile>;
    using Codec = lu::Codec<Profile>;
    using Operation = lu::Operation;
    auto* process = kernel.scheduler().find(pid);
    if (!process || process->record_count() == 0)
    {
        return -3;
    }
    auto& space = process->resources().native_space;
    auto send_result = [&](i64 result, u64 flags)
    {
        if (result == -32 && !(flags & lu::UnixMessageCodec<Profile>::nosignal))
        {
            native::queue_pipe_sigpipe(kernel, *process, kernel.scheduler().current_tid(smp::current_cpu()));
        }
        return result;
    };
    const auto unix_message = [&](bool receive, u64 fd, u64 header, u64 flags, u64* wait_key = nullptr)
    {
        return native::unix_message<Profile>(
            kernel.posix(),
            receive,
            fd,
            header,
            flags,
            [&](u64 address, std::span<u8> bytes)
            { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
            [&](u64 address, std::span<const u8> bytes)
            { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); },
            [&](u64 address, usize length)
            { return uaccess::user_range(space, static_cast<uptr>(address), length, true); },
            [&]() -> Result<sched::UnixName>
            {
                const auto* slot = process->fd_table().entry(static_cast<i32>(static_cast<u32>(fd)));
                if (!slot || !slot->used)
                {
                    return Status::bad_descriptor("the receiving socket was closed");
                }
                return kernel.scheduler().unix_name(slot->description, true);
            },
            wait_key
        );
    };
    const u64 number = Bridge::syscall_number(frame);
    if (classified.number() != number)
    {
        classified = lu::ClassifiedCall<Profile>{number};
    }
    const auto unix_operation = classified.socket() != lu::TcpCall::none
                                    ? native::linux_unix_path_call<Profile>(frame, kernel.scheduler(), *process)
                                    : lu::UnixPathCall::none;
    if (unix_operation != lu::UnixPathCall::none)
    {
        const auto* caller = kernel.scheduler().current_thread();
        if (!caller || caller->owner != pid || caller->state != sched::ProcessState::running)
        {
            return -22;
        }
        const auto first = Bridge::decode_call(frame, 4);
        if (!first)
        {
            return -14;
        }
        if (unix_operation == lu::UnixPathCall::sendmsg || unix_operation == lu::UnixPathCall::recvmsg)
        {
            const bool receive = unix_operation == lu::UnixPathCall::recvmsg;
            const auto& m = first.value().arguments;
            const auto result = native::run_unix_path_call(
                kernel.scheduler(),
                *process,
                unix_operation,
                m[0],
                (m[2] & lu::UnixMessageCodec<Profile>::dontwait) != 0,
                complete,
                [&](u64& key) { return unix_message(receive, m[0], m[1], m[2], &key); }
            );
            return receive ? result : send_result(result, m[2]);
        }
        const bool transfer =
            unix_operation == lu::UnixPathCall::sendto || unix_operation == lu::UnixPathCall::recvfrom;
        const usize count =
            (unix_operation == lu::UnixPathCall::getsockopt || unix_operation == lu::UnixPathCall::setsockopt) ? 5
            : transfer                                                                                         ? 6
                                                                                                               : 4;
        bool dontwait = false;
        if (transfer)
        {
            // send/recv without flags or address are a stream's write and read
            // (blocking, SIGPIPE): the shared descriptor path runs them.
            auto all = Bridge::decode_call_copying_stack(
                frame,
                6,
                [&](uptr address, std::span<u8> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); }
            );
            if (!all)
            {
                return -14;
            }
            const auto& t = all.value().arguments;
            dontwait = (t[3] & lu::UnixMessageCodec<Profile>::dontwait) != 0;
            const auto pin = kernel.posix().pin(static_cast<i32>(t[0]));
            if (pin && !pin->unix_datagram && !(t[3] & Codec::word_mask) && !(t[4] & Codec::word_mask))
            {
                hw::Syscall call{
                    static_cast<uptr>(
                        unix_operation == lu::UnixPathCall::sendto ? syscall::Number::write : syscall::Number::read
                    ),
                    {static_cast<uptr>(t[0]),
                     static_cast<uptr>(t[1] & Codec::word_mask),
                     static_cast<uptr>(t[2] & Codec::word_mask),
                     0,
                     0,
                     0}
                };
                return native(call, complete);
            }
        }
        const auto run = [&](u64& connect_key) -> i64
        {
            return native::unix_pathname<Profile>(
                kernel.posix(),
                kernel.scheduler(),
                *process,
                unix_operation,
                first.value().arguments,
                [&](std::array<u64, 6>) -> Result<std::array<u64, 6>>
                {
                    auto copied = Bridge::decode_call_copying_stack(
                        frame,
                        count,
                        [&](uptr address, std::span<u8> bytes)
                        { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); }
                    );
                    if (!copied)
                    {
                        return copied.status();
                    }
                    return copied.value().arguments;
                },
                [&](u64 address, std::span<u8> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
                [&](u64 address, std::span<const u8> bytes)
                { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); },
                [&](u64 address, usize length)
                { return uaccess::user_range(space, static_cast<uptr>(address), length, true); },
                &connect_key
            );
        };
        const auto result = native::run_unix_path_call(
            kernel.scheduler(),
            *process,
            unix_operation,
            first.value().arguments[0],
            dontwait,
            complete,
            run
        );
        return unix_operation == lu::UnixPathCall::sendto ? send_result(result, first.value().arguments[3]) : result;
    }
    using Sockets = lu::SocketPairCodec<Profile>;
    using Messages = lu::UnixMessageCodec<Profile>;
    using Memfd = lu::MemfdCodec<Profile>;
    const auto network = classified.socket();
    const bool route_data = route_data_call(network);
    const bool route_options = network == RouteCall::setsockopt || network == RouteCall::getsockopt;
    if (network == RouteCall::socket || route_data || route_options || network == RouteCall::bind
        || network == RouteCall::connect || network == RouteCall::getsockname || network == RouteCall::getpeername)
    {
        auto call = Bridge::decode_call(frame, 3);
        if (!call)
        {
            return -14;
        }
        const auto first = call.value().arguments[0];
        if (network == RouteCall::socket
                ? first == 16
                : kernel.scheduler().socket_provider(process->resources(), static_cast<i32>(first))
                      == sched::SchedulerState::SocketProvider::route)
        {
            if (route_options || network == RouteCall::sendto || network == RouteCall::recvfrom)
            {
                call = Bridge::decode_call_copying_stack(
                    frame,
                    route_options ? 5 : 6,
                    [&](uptr address, std::span<u8> bytes)
                    { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); }
                );
            }
            return call ? route_dump<Profile>(kernel, *process, network, call.value().arguments) : -14;
        }
    }
    constexpr u32 close_range_number = Profile == lu::Profile::mips     ? 4436
                                       : Profile == lu::Profile::mips64 ? 5436
                                                                        : 436;
    if (number == close_range_number)
    {
        auto call = Bridge::decode_call(frame, 3);
        if (!call)
        {
            return -14;
        }
        const auto& args = call.value().arguments;
        const u32 first = args[0], last = args[1], flags = args[2];
        if (first > last || (flags & ~6u))
        {
            return -22;
        }
        if (first >= sched::max_process_fds)
        {
            return 0;
        }
        const u32 end = last < sched::max_process_fds ? last : sched::max_process_fds - 1;
        // Only threads of this process can share its table.
        if ((flags & 2) && process->live_count() > 1)
        {
            return -95;
        }
        if (flags & 4)
        {
            auto& resources = process->resources();
            const sched::FilesLock::Lock::Guard files(resources.files_lock.lock());
            for (u32 fd = first; fd <= end; ++fd)
            {
                if (auto* slot = resources.files.entry(fd); slot && slot->used)
                {
                    static_cast<void>(resources.files.set_close_on_exec(fd, true));
                }
            }
        }
        else
        {
            static_cast<void>(kernel.posix().close_range(first, end));
        }
        return 0;
    }
    const bool memfd_create = number == Memfd::number;
    const bool direct_socketpair = number == Sockets::numbers.direct;
    const bool direct_message = number == Messages::numbers.sendmsg || number == Messages::numbers.recvmsg;
    const bool legacy_socketcall = Sockets::numbers.legacy_socketcall && number == Sockets::numbers.legacy_socketcall;
    const auto is = [&](Operation operation) __attribute__((always_inline)) { return classified.is(operation); };
    if (const auto op = classified.operation(); op >= Operation::shmget && op <= Operation::ipc)
    {
        constexpr auto wire = lu::SysvWire::target<Profile>();
        if (auto resumed = native::sysv_resume(kernel, *process, wire))
        {
            return *resumed;
        }
        auto decoded = Bridge::decode_call_copying_stack(
            frame,
            wire.arguments(op),
            [&](uptr address, std::span<u8> destination)
            { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
        );
        if (!decoded)
        {
            return -14;
        }
        return native::sysv_call(kernel, *process, wire, op, decoded.value().arguments, complete);
    }
    if (classified.operation() >= Operation::sched_getscheduler && classified.operation() <= Operation::sched_setattr)
    {
        return scheduling<Profile>(kernel, *process, space, classified.operation(), frame);
    }
    if (classified.operation() >= Operation::mlock && classified.operation() <= Operation::munlockall)
    {
        const auto arguments = Bridge::decode_call(frame, 3);
        if (!arguments)
        {
            return -14;
        }
        const auto& a = arguments.value().arguments;
        const bool privileged = process->credential_word(sched::ProcessControlBlock::CredentialWord::euid) == 0;
        Status status{};
        if (is(Operation::mlockall) || is(Operation::munlockall))
        {
            constexpr u32 unit = Profile == lu::Profile::ppc ? 0x2000 : 1;
            const u32 flags = is(Operation::mlockall) ? static_cast<u32>(a[0]) : 0;
            if (is(Operation::mlockall) && (!(flags & (3 * unit)) || (flags & ~(7 * unit))))
            {
                return -22;
            }
            status = native::native_mlockall(process->resources(), flags / unit, privileged);
        }
        else
        {
            const u32 flags = is(Operation::mlock2) ? static_cast<u32>(a[2]) : 0;
            if (flags & ~1u)
            {
                return -22;
            }
            status = native::native_mlock(process->resources(), a[0], a[1], !is(Operation::munlock), privileged, flags);
        }
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::poll) || is(Operation::ppoll) || is(Operation::ppoll_time64))
    {
        auto decoded = Bridge::decode_call_copying_stack(
            frame,
            is(Operation::poll) ? 3 : 5,
            [&](uptr address, std::span<u8> destination)
            { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
        );
        if (!decoded)
        {
            return -14;
        }
        const auto& a = decoded.value().arguments;
        using Poll = lu::PollCodec<Profile>;
        const bool precise = !is(Operation::poll);
        const auto format = Codec::profile.word_bytes == 8 || is(Operation::ppoll_time64)
                                ? lu::TimeFormat::kernel_timespec
                                : lu::TimeFormat::legacy_timespec;
        native::PollRequest request{};
        request.output = static_cast<uptr>(a[0]);
        request.big_endian = Codec::profile.big_endian;
        request.linux_events = true;
        request.read_normal = Poll::read_normal;
        request.write_normal = Poll::write_normal;
        lu::Timespec interval{};
        bool finite{};
        if (precise)
        {
            if (a[2])
            {
                std::array<u8, 16> bytes{};
                const auto size = Codec::timespec_size(format);
                if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[2]), size))
                {
                    return -14;
                }
                auto time = Codec::decode_timespec({bytes.data(), size}, format);
                if (!time || time.value().seconds < 0)
                {
                    return -22;
                }
                interval = time.value();
                finite = true;
            }
        }
        else
        {
            const auto milliseconds = static_cast<i32>(static_cast<u32>(a[2]));
            if (milliseconds >= 0)
            {
                interval = {milliseconds / 1000, (milliseconds % 1000) * 1000000};
                finite = true;
            }
        }
        request.immediate = finite && !interval.seconds && !interval.nanoseconds;
        request.timed = finite && !request.immediate;
        if (request.timed)
        {
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return -syscall::ErrnoMapper::errno_for(now.status());
            }
            const auto end = Poll::end_time(now.value(), interval);
            const auto deadline = lu::linux_sleep_deadline(0, {end.seconds, end.nanoseconds}, true);
            request.timeout = {static_cast<i64>(deadline / 1000000000), static_cast<i64>(deadline % 1000000000)};
            request.absolute = true;
            if (precise)
            {
                request.timeout_output = {
                    static_cast<uptr>(a[2]),
                    end,
                    static_cast<u8>(Codec::timespec_size(format) / 2),
                    Codec::profile.big_endian
                };
            }
        }
        // Linux validates timeout, then mask, then nfds and descriptor input.
        native::PollSignalMaskScope mask_scope{kernel, pid, complete};
        if (precise && a[3])
        {
            using Mask = native::SignalMaskCodec<Profile>;
            if (a[4] != Mask::bytes)
            {
                return -22;
            }
            std::array<std::byte, Mask::bytes> mask{};
            if (!uaccess::copy_from_user(space, mask.data(), static_cast<uptr>(a[3]), mask.size()))
            {
                return -14;
            }
            if (const auto result = mask_scope.begin(Mask::sanitize(Mask::decode(mask))); result)
            {
                return result;
            }
        }
        auto failed_poll = [&](i64 error)
        {
            if (request.timeout_output.address)
            {
                if (auto now = arch::monotonic_nanoseconds(); now)
                {
                    native::finish_poll_timeout(space, request.timeout_output, now.value());
                }
            }
            return error;
        };
        // The Linux syscall takes unsigned int even where musl nfds_t is long.
        const auto nfds = static_cast<u32>(a[1]);
        if (nfds > static_cast<u32>(process->resources().limits.descriptors()))
        {
            return failed_poll(-22);
        }
        sched::FileBuffer<ok_pollfd, sched::descriptor_ceiling, 16> input;
        if (!input.ensure(kernel.scheduler().file_pages(), nfds))
        {
            return failed_poll(-12);
        }
        constexpr usize chunk = 16;
        std::array<u8, Poll::record_size * chunk> bytes{};
        for (usize offset = 0; offset < nfds; offset += chunk)
        {
            const auto n = nfds - offset < chunk ? nfds - offset : chunk;
            const auto address = request.output + offset * Poll::record_size;
            if (address < request.output
                || !uaccess::copy_from_user(space, bytes.data(), address, n * Poll::record_size))
            {
                return failed_poll(-14);
            }
            for (usize i = 0; i < n; ++i)
            {
                input[offset + i] = Poll::decode(
                    std::span<const u8, Poll::record_size>{bytes.data() + i * Poll::record_size, Poll::record_size}
                );
            }
        }
        request.input = &input;
        request.input_count = nfds;
        return native::begin_poll(kernel, pid, request, complete);
    }
    constexpr std::array<u32, static_cast<usize>(lu::Profile::count)>
        msync_numbers{144, 26, 227, 144, 227, 227, 227, 4144, 5025, 144};
    if (number == msync_numbers[static_cast<usize>(Profile)])
    {
        auto call = Bridge::decode_call(frame, 3);
        if (!call)
        {
            return -14;
        }
        const auto& args = call.value().arguments;
        auto status = native::native_msync(process->resources(), args[0], args[1], args[2]);
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (Profile != lu::Profile::rv32 && number == lu::LinuxNumbers<Profile>::gettimeofday)
    {
        const auto tv = static_cast<uptr>(Bridge::template argument<0>(frame));
        const auto tz = static_cast<uptr>(Bridge::template argument<1>(frame));
        if (tv)
        {
            const auto now = time::public_clock(0);
            if (!now)
            {
                return -5;
            }
            using Word = std::conditional_t<Codec::profile.word_bytes == 4, u32, u64>;
            Word fields[]{static_cast<Word>(now.value().seconds), now.value().nanoseconds / 1000};
            if constexpr (Codec::profile.big_endian != (std::endian::native == std::endian::big))
            {
                fields[0] = std::byteswap(fields[0]);
                fields[1] = std::byteswap(fields[1]);
            }
            if (!uaccess::copy_to_user(space, tv, fields, sizeof(fields)))
            {
                return -14;
            }
        }
        const u32 utc[2]{};
        return !tz || uaccess::copy_to_user(space, tz, utc, sizeof(utc)) ? 0 : -14;
    }
    using Usage = lu::UsageCodec<Profile>;
    if (number == Usage::getrusage || number == Usage::times)
    {
        const bool times = number == Usage::times;
        const auto call = Bridge::decode_call(frame, times ? 1 : 2);
        if (!call)
        {
            return -14;
        }
        const auto& args = call.value().arguments;
        const auto address = static_cast<uptr>(args[times ? 0 : 1]);
        lu::UsageRecord record{{}, Codec::profile.word_bytes, Codec::profile.big_endian};
        if (!times)
        {
            const auto who = static_cast<i32>(args[0]);
            if (who < -1 || who > 1)
            {
                return -22;
            }
            record.usage(kernel.scheduler().cpu_usage(*process, who));
            return uaccess::copy_to_user(space, address, record.bytes.data(), 18 * record.width) ? 0 : -14;
        }
        if (address)
        {
            record.times(kernel.scheduler().cpu_usage(*process, 0), kernel.scheduler().cpu_usage(*process, -1));
            if (!uaccess::copy_to_user(space, address, record.bytes.data(), 4 * record.width))
            {
                return -14;
            }
        }
        const auto now = arch::monotonic_nanoseconds();
        return now ? static_cast<i64>(record.ticks(now.value()) & Codec::word_mask) : -5;
    }
    // The desktop ABI (ok/abi/linux_desktop.hpp, docs/modules/desktop-abi.md).
    if (classified.desktop())
    {
        using D = lu::DesktopCodec<Profile>;
        auto named = [&](u32 call) { return D::available(call) && number == call; };
        const bool timer_call = named(D::timerfd_create) || named(D::timerfd_settime) || named(D::timerfd_gettime)
                                || named(D::timerfd_settime64) || named(D::timerfd_gettime64);
        const bool signal_call = named(D::signalfd) || named(D::signalfd4);
        const bool pwait2 = number == lu::LinuxNumbers<Profile>::epoll_pwait2;
        const bool pwait = pwait2 || named(D::epoll_pwait);
        if (named(D::epoll_create) || named(D::epoll_create1) || named(D::epoll_ctl) || named(D::epoll_wait) || pwait
            || named(D::eventfd) || named(D::eventfd2) || named(D::flock) || named(D::mremap) || timer_call
            || signal_call)
        {
            const auto* thread = kernel.scheduler().current_thread();
            if (!thread || thread->owner != pid || thread->state != sched::ProcessState::running)
            {
                return -22;
            }
            const usize arguments = pwait              ? 6
                                    : named(D::mremap) ? 5
                                    : (named(D::epoll_ctl) || named(D::epoll_wait) || named(D::timerfd_settime)
                                       || named(D::timerfd_settime64) || named(D::signalfd4))
                                        ? 4
                                    : named(D::signalfd) ? 3
                                    : (named(D::flock) || named(D::eventfd2) || named(D::timerfd_create)
                                       || named(D::timerfd_gettime) || named(D::timerfd_gettime64))
                                        ? 2
                                        : 1;
            auto decoded_desktop = Bridge::decode_call_copying_stack(
                frame,
                arguments,
                [&](uptr address, std::span<u8> destination)
                { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
            );
            if (!decoded_desktop)
            {
                return -14;
            }
            const auto& d = decoded_desktop.value().arguments;
            const auto int_argument = [&](usize index) { return static_cast<i32>(static_cast<u32>(d[index])); };
            const auto load = [&](std::span<const u8> bytes)
            {
                u64 value{};
                for (usize i = 0; i < bytes.size(); ++i)
                {
                    value |= u64{bytes[i]} << (8 * (Codec::profile.big_endian ? bytes.size() - 1 - i : i));
                }
                return value;
            };
            if (named(D::epoll_create))
            {
                return int_argument(0) <= 0 ? -22 : native::desktop_epoll_create(kernel, pid, false);
            }
            if (named(D::epoll_create1))
            {
                const auto flags = static_cast<u32>(d[0]);
                if (flags & ~D::cloexec)
                {
                    return -22;
                }
                return native::desktop_epoll_create(kernel, pid, (flags & D::cloexec) != 0);
            }
            if (named(D::epoll_ctl))
            {
                const auto operation = static_cast<u32>(d[1]);
                if (operation != D::epoll_ctl_add && operation != D::epoll_ctl_del && operation != D::epoll_ctl_mod)
                {
                    return -22;
                }
                u32 events{};
                u64 data{};
                if (operation != D::epoll_ctl_del)
                {
                    std::array<u8, 16> record{};
                    if (!uaccess::copy_from_user(
                            space,
                            record.data(),
                            static_cast<uptr>(d[3] & Codec::word_mask),
                            D::event_bytes
                        ))
                    {
                        return -14;
                    }
                    events = static_cast<u32>(load(std::span<const u8>{record}.first(4)));
                    data = load(std::span<const u8>{record}.subspan(D::data_offset, 8));
                }
                return native::desktop_epoll_control(
                    kernel,
                    pid,
                    int_argument(0),
                    operation,
                    int_argument(2),
                    events,
                    data
                );
            }
            if (named(D::epoll_wait) || pwait)
            {
                const auto capacity = int_argument(2);
                if (capacity <= 0 || static_cast<u32>(capacity) > 0x7fffffffU / D::event_bytes)
                {
                    return -22;
                }
                native::PollRequest request{};
                request.output = static_cast<uptr>(d[1] & Codec::word_mask);
                request.big_endian = Codec::profile.big_endian;
                const auto milliseconds = int_argument(3);
                lu::Timespec delay{milliseconds / 1000, (milliseconds % 1000) * 1000000};
                const bool finite = pwait2 ? (d[3] & Codec::word_mask) != 0 : milliseconds >= 0;
                if (pwait2 && finite)
                {
                    std::array<u8, 16> bytes{};
                    if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(d[3]), bytes.size()))
                    {
                        return -14;
                    }
                    auto interval = Codec::decode_timespec(bytes, lu::TimeFormat::kernel_timespec);
                    if (!interval || interval.value().seconds < 0)
                    {
                        return -22;
                    }
                    delay = interval.value();
                }
                request.immediate = finite && !delay.seconds && !delay.nanoseconds;
                request.timed = finite && !request.immediate;
                if (request.timed)
                {
                    using Poll = lu::PollCodec<Profile>;
                    auto now = arch::monotonic_nanoseconds();
                    if (!now)
                    {
                        return -syscall::ErrnoMapper::errno_for(now.status());
                    }
                    const auto end = Poll::end_time(now.value(), delay);
                    const auto deadline = lu::linux_sleep_deadline(0, {end.seconds, end.nanoseconds}, true);
                    request.timeout = {
                        static_cast<i64>(deadline / 1000000000),
                        static_cast<i64>(deadline % 1000000000)
                    };
                    request.absolute = true;
                }
                native::PollSignalMaskScope mask_scope{kernel, pid, complete};
                if (pwait && (d[4] & Codec::word_mask))
                {
                    using Mask = native::SignalMaskCodec<Profile>;
                    if ((d[5] & Codec::word_mask) != Mask::bytes)
                    {
                        return -22;
                    }
                    std::array<std::byte, Mask::bytes> mask{};
                    if (!uaccess::copy_from_user(
                            space,
                            mask.data(),
                            static_cast<uptr>(d[4] & Codec::word_mask),
                            mask.size()
                        ))
                    {
                        return -14;
                    }
                    if (const auto result = mask_scope.begin(Mask::sanitize(Mask::decode(mask))); result)
                    {
                        return result;
                    }
                }
                native::EpollOutput layout{};
                layout.capacity = static_cast<u32>(capacity);
                layout.record_bytes = static_cast<u8>(D::event_bytes);
                layout.data_offset = static_cast<u8>(D::data_offset);
                return native::desktop_epoll_wait(kernel, pid, int_argument(0), request, layout, complete);
            }
            if (named(D::eventfd))
            {
                return native::desktop_eventfd(kernel, pid, static_cast<u32>(d[0]), false, false, false);
            }
            if (named(D::eventfd2))
            {
                const auto flags = static_cast<u32>(d[1]);
                if (flags & ~(D::cloexec | D::nonblock | D::efd_semaphore))
                {
                    return -22;
                }
                return native::desktop_eventfd(
                    kernel,
                    pid,
                    static_cast<u32>(d[0]),
                    (flags & D::cloexec) != 0,
                    (flags & D::nonblock) != 0,
                    (flags & D::efd_semaphore) != 0
                );
            }
            if (named(D::flock))
            {
                const auto operation = static_cast<u32>(d[1]);
                const u32 kind = operation & ~D::lock_nb;
                if (kind != D::lock_sh && kind != D::lock_ex && kind != D::lock_un)
                {
                    return -22;
                }
                return native::desktop_flock(
                    kernel,
                    pid,
                    int_argument(0),
                    kind,
                    (operation & D::lock_nb) != 0,
                    complete
                );
            }
            if (timer_call)
            {
                using Timer = lu::TimerCodec<Profile>;
                const auto format =
                    Codec::profile.word_bytes == 8 || named(D::timerfd_settime64) || named(D::timerfd_gettime64)
                        ? lu::TimeFormat::kernel_timespec
                        : lu::TimeFormat::legacy_timespec;
                const usize record = Timer::itimerspec_bytes(format);
                if (named(D::timerfd_create))
                {
                    const auto flags = static_cast<u32>(d[1]);
                    if (flags & ~(D::cloexec | D::nonblock))
                    {
                        return -22;
                    }
                    return native::desktop_timerfd_create(
                        kernel,
                        pid,
                        int_argument(0),
                        (flags & D::cloexec) != 0,
                        (flags & D::nonblock) != 0
                    );
                }
                std::array<u8, 32> bytes{};
                u64 value_ns{}, interval_ns{};
                i64 result{};
                const auto output = static_cast<uptr>(
                    d[named(D::timerfd_gettime) || named(D::timerfd_gettime64) ? 1 : 3] & Codec::word_mask
                );
                if (named(D::timerfd_gettime) || named(D::timerfd_gettime64))
                {
                    result = native::desktop_timerfd_gettime(kernel, pid, int_argument(0), value_ns, interval_ns);
                }
                else
                {
                    if (!uaccess::copy_from_user(
                            space,
                            bytes.data(),
                            static_cast<uptr>(d[2] & Codec::word_mask),
                            record
                        ))
                    {
                        return -14;
                    }
                    const auto flags = static_cast<u32>(d[1]);
                    if (flags & ~(D::tfd_timer_abstime | D::tfd_timer_cancel_on_set))
                    {
                        return -22;
                    }
                    // TFD_TIMER_CANCEL_ON_SET needs an absolute CLOCK_REALTIME timer.
                    if (flags & D::tfd_timer_cancel_on_set)
                    {
                        return -22;
                    }
                    auto setting = Timer::decode_itimerspec(std::span<const u8>{bytes}.first(record), format);
                    if (!setting)
                    {
                        return -22;
                    }
                    u64 old_value{}, old_interval{};
                    result = native::desktop_timerfd_settime(
                        kernel,
                        pid,
                        int_argument(0),
                        (flags & D::tfd_timer_abstime) != 0,
                        setting.value().value,
                        setting.value().interval,
                        old_value,
                        old_interval
                    );
                    value_ns = old_value;
                    interval_ns = old_interval;
                    if (!output)
                    {
                        return result;
                    }
                }
                if (result)
                {
                    return result;
                }
                bytes = {};
                if (!Timer::encode_itimerspec(std::span<u8>{bytes}.first(record), format, {interval_ns, value_ns}))
                {
                    return -22;
                }
                return uaccess::copy_to_user(space, output, bytes.data(), record) ? 0 : -14;
            }
            if (signal_call)
            {
                using Mask = native::SignalMaskCodec<Profile>;
                const auto flags = named(D::signalfd4) ? static_cast<u32>(d[3]) : 0u;
                if (flags & ~(D::cloexec | D::nonblock))
                {
                    return -22;
                }
                if ((d[2] & Codec::word_mask) != Mask::bytes)
                {
                    return -22;
                }
                std::array<std::byte, Mask::bytes> mask{};
                if (!uaccess::copy_from_user(
                        space,
                        mask.data(),
                        static_cast<uptr>(d[1] & Codec::word_mask),
                        mask.size()
                    ))
                {
                    return -14;
                }
                return native::desktop_signalfd(
                    kernel,
                    pid,
                    int_argument(0),
                    Mask::sanitize(Mask::decode(mask)),
                    (flags & D::cloexec) != 0,
                    (flags & D::nonblock) != 0
                );
            }
            // mremap: MREMAP_MAYMOVE only (FIXED and DONTUNMAP are refused).
            const auto flags = static_cast<u32>(d[3]);
            if (flags & ~D::mremap_maymove)
            {
                return -22;
            }
            return native::desktop_mremap(
                kernel,
                pid,
                static_cast<uptr>(d[0] & Codec::word_mask),
                static_cast<usize>(d[1] & Codec::word_mask),
                static_cast<usize>(d[2] & Codec::word_mask),
                (flags & D::mremap_maymove) != 0
            );
        }
    }
    std::optional<lu::StatCall> stat_call;
    if (is(Operation::statx))
    {
        stat_call = lu::StatCall::statx;
    }
    if constexpr (lu::StatCodec<Profile>::has_kernel_stat)
    {
        if (is(Operation::fstat))
        {
            stat_call = lu::StatCall::fstat;
        }
        else if (is(Operation::newfstatat))
        {
            stat_call = lu::StatCall::newfstatat;
        }
        if constexpr (Profile == lu::Profile::x86_64)
        {
            if (is(Operation::stat))
            {
                stat_call = lu::StatCall::stat;
            }
            else if (is(Operation::lstat))
            {
                stat_call = lu::StatCall::lstat;
            }
        }
    }
    if (stat_call)
    {
        // Capture the saved frame, O32 stack word and pathname together before
        // another dispatcher branch can decode or reread user memory.
        auto captured = native::OwnedStatRequest<Profile>::capture(
            frame,
            [&](uptr address, std::span<u8> destination) -> Status
            { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); },
            [&](u64 address, PathString& path) -> Status
            { return copy_pathname(space, static_cast<uptr>(address), path); }
        );
        if (!captured)
        {
            return -syscall::ErrnoMapper::errno_for(captured.status());
        }
        auto payload = captured.value().take();
        if (!payload)
        {
            return -syscall::ErrnoMapper::errno_for(payload.status());
        }
        return payload.value().execute_synchronous(
            [&](lu::StatRequest request, std::string_view path) -> Result<posix::FileStatus>
            {
                if (request.direct_fd || (path.empty() && request.fd != posix::at_FDCWD))
                {
                    if (!kernel.scheduler().pin_descriptor(process->resources(), request.fd, true))
                    {
                        return Status::bad_descriptor("Linux fstat descriptor is not live");
                    }
                    return kernel.posix().fstat(request.fd);
                }
                return kernel.posix().statat(request.fd, path, request.flags);
            },
            [&](u64 address, usize length) -> bool
            { return uaccess::user_range(space, static_cast<uptr>(address), length, true); },
            [&](u64 address, std::span<const u8> bytes) -> Status
            { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
        );
    }
    std::optional<lu::ChmodCall> chmod_call;
    if (is(Operation::chmod))
    {
        chmod_call = lu::ChmodCall::chmod;
    }
    else if (is(Operation::fchmod))
    {
        chmod_call = lu::ChmodCall::fchmod;
    }
    else if (is(Operation::fchmodat))
    {
        chmod_call = lu::ChmodCall::fchmodat;
    }
    else if (is(Operation::fchmodat2))
    {
        chmod_call = lu::ChmodCall::fchmodat2;
    }
    std::optional<lu::AccessCall> access_call;
    if (is(Operation::access))
    {
        access_call = lu::AccessCall::access;
    }
    else if (is(Operation::faccessat))
    {
        access_call = lu::AccessCall::faccessat;
    }
    else if (is(Operation::faccessat2))
    {
        access_call = lu::AccessCall::faccessat2;
    }
    const auto credential_call = classified.credentials() ? linux_credentials::select<Profile>(number) : std::nullopt;
    const bool changing_ids =
        (credential_call && !credential_call->getter) || is(Operation::setgroups) || is(Operation::setgroups32);
    if (credential_call || changing_ids || access_call || is(Operation::ioctl))
    {
        // An exported adapter caller cannot select another PCB merely by
        // supplying its PID. Bind identity access before decoding user memory.
        const auto* thread = kernel.scheduler().current_thread();
        if (!thread || thread->owner != pid || thread->state != sched::ProcessState::running)
        {
            return -22;
        }
    }
    usize count = 0;
    if (credential_call)
    {
        count = credential_call->arguments;
    }
    else if (access_call)
    {
        count = lu::AccessCallAdapter<Profile>::argument_count(*access_call);
    }
    else if (direct_socketpair)
    {
        count = 4;
    }
    else if (direct_message)
    {
        count = 3;
    }
    else if (legacy_socketcall)
    {
        count = 2;
    }
    else if (chmod_call)
    {
        count = lu::ChmodCallAdapter<Profile>::argument_count(*chmod_call);
    }
    else if (
        is(Operation::fork) || is(Operation::getpid) || is(Operation::getppid) || is(Operation::gettid)
        || is(Operation::getpgrp) || is(Operation::setsid) || is(Operation::getuid) || is(Operation::geteuid)
        || is(Operation::getgid) || is(Operation::getegid) || is(Operation::getuid32) || is(Operation::geteuid32)
        || is(Operation::getgid32) || is(Operation::getegid32)
    )
    {
        count = 0;
    }
    else if (is(Operation::inotify_add_watch) || is(Operation::inotify_rm_watch))
    {
        count = is(Operation::inotify_add_watch) ? 3 : 2;
    }
    else if (is(Operation::inotify_init) || is(Operation::inotify_init1))
    {
        count = is(Operation::inotify_init1) ? 1 : 0;
    }
    else if (is(Operation::ioctl))
    {
        count = 3;
    }
    else if (is(Operation::getpgid) || is(Operation::getsid))
    {
        count = 1;
    }
    else if (is(Operation::setpgid))
    {
        count = 2;
    }
    else if (is(Operation::mknod) || is(Operation::mknodat))
    {
        count = is(Operation::mknod) ? 3 : 4;
    }
    else if (is(Operation::preadv) || is(Operation::pwritev))
    {
        count = 5;
    }
    else if (is(Operation::preadv2) || is(Operation::pwritev2))
    {
        count = 6;
    }
    else if (is(Operation::sendfile) || is(Operation::sendfile64))
    {
        count = 4;
    }
    else if (is(Operation::copy_file_range) || number == lu::LinuxNumbers<Profile>::splice)
    {
        count = 6;
    }
    else if (is(Operation::pread64) || is(Operation::pwrite64))
    {
        count = Codec::profile.word_bytes == 8 ? 4 : (Codec::profile.aligned_64bit_pairs ? 6 : 5);
    }
    else if (
        is(Operation::ftruncate) || is(Operation::ftruncate64) || is(Operation::truncate) || is(Operation::truncate64)
    )
    {
        count = Codec::profile.word_bytes == 8 ? 2
                                               : ((is(Operation::ftruncate64) || is(Operation::truncate64))
                                                      ? (Codec::profile.aligned_64bit_pairs ? 4 : 3)
                                                      : 2);
    }
    else if (is(Operation::select) || is(Operation::_newselect))
    {
        count = lu::SelectCodec<Profile>::old_select && is(Operation::select) ? 1 : 5;
    }
    else if (is(Operation::pselect6) || is(Operation::pselect6_time64))
    {
        count = 6;
    }
    else if (is(Operation::futex) || is(Operation::futex_time64))
    {
        count = 4;
    }
    else if (is(Operation::set_robust_list))
    {
        count = 2;
    }
    else if (is(Operation::get_robust_list))
    {
        count = 3;
    }
    else if (is(Operation::rt_sigprocmask))
    {
        count = 4;
    }
    else if (is(Operation::getdents64))
    {
        count = 3;
    }
    else if (is(Operation::clock_settime) || is(Operation::clock_settime32) || is(Operation::clock_settime64))
    {
        count = 2;
    }
    else if (is(Operation::umask))
    {
        count = 1;
    }
    else if (is(Operation::mkdir))
    {
        count = 2;
    }
    else if (is(Operation::mkdirat))
    {
        count = 3;
    }
    else if (is(Operation::unlink) || is(Operation::rmdir))
    {
        count = 1;
    }
    else if (is(Operation::unlinkat))
    {
        count = 3;
    }
    else if (is(Operation::rename))
    {
        count = 2;
    }
    else if (is(Operation::renameat))
    {
        count = 4;
    }
    else if (is(Operation::renameat2))
    {
        count = 5;
    }
    else if (is(Operation::lseek))
    {
        count = 3;
    }
    else if (is(Operation::_llseek))
    {
        count = 5;
    }
    else if (is(Operation::clone) || number == lu::LinuxNumbers<Profile>::clone3)
    {
        count = 2;
    }
    else if (is(Operation::execveat))
    {
        count = 5;
    }
    else if (is(Operation::execve))
    {
        count = 3;
    }
    else if (is(Operation::wait4))
    {
        count = 4;
    }
    else if (is(Operation::fallocate))
    {
        count = Codec::profile.word_bytes == 8 ? 4 : 6;
    }
    else if (is(Operation::fadvise64) || is(Operation::fadvise64_64) || is(Operation::arm_fadvise64_64))
    {
        count = Codec::profile.word_bytes == 8 ? 4 : (Profile == lu::Profile::i386 && is(Operation::fadvise64)) ? 5 : 6;
    }
    else if (is(Operation::getpriority) || is(Operation::setpriority))
    {
        count = is(Operation::getpriority) ? 2 : 3;
    }
    else if (is(Operation::pidfd_open))
    {
        count = 2;
    }
    else if (is(Operation::waitid))
    {
        count = 5;
    }
    else if (is(Operation::chdir) || is(Operation::fchdir))
    {
        count = 1;
    }
    else if (is(Operation::getcwd) || (is(Operation::nanosleep) || is(Operation::nanosleep_time32)))
    {
        count = 2;
    }
    else if (
        (is(Operation::clock_nanosleep) || is(Operation::clock_nanosleep_time32))
        || is(Operation::clock_nanosleep_time64)
    )
    {
        count = 4;
    }
    else if ((is(Operation::clock_getres) || is(Operation::clock_getres_time32)) || is(Operation::clock_getres_time64))
    {
        count = 2;
    }
    else if (is(Operation::readlink))
    {
        count = 3;
    }
    else if (is(Operation::readlinkat))
    {
        count = 4;
    }
    else if (is(Operation::pipe))
    {
        count = lu::PipeCodec<Profile>::register_pair ? 0 : 1;
    }
    else if (is(Operation::pipe2))
    {
        count = 2;
    }
    else if (is(Operation::dup))
    {
        count = 1;
    }
    else if (is(Operation::dup2))
    {
        count = 2;
    }
    else if (is(Operation::dup3) || is(Operation::fcntl) || is(Operation::fcntl64))
    {
        count = 3;
    }
    else if (
        is(Operation::read) || is(Operation::write) || is(Operation::readv) || is(Operation::writev)
        || is(Operation::getrandom) || is(Operation::madvise) || is(Operation::mprotect)
    )
    {
        count = 3;
    }
    else if (
        is(Operation::brk) || is(Operation::fsync) || is(Operation::fdatasync) || is(Operation::close)
        || is(Operation::exit) || is(Operation::exit_group) || is(Operation::set_tid_address)
        || is(Operation::set_thread_area) || is(Operation::arm_set_tls)
    )
    {
        count = 1;
    }
    else if (
        is(Operation::munmap) || is(Operation::arch_prctl) || is(Operation::prctl) || is(Operation::clock_gettime)
        || is(Operation::clock_gettime32) || is(Operation::clock_gettime64)
    )
    {
        count = 2;
    }
    else if (is(Operation::open))
    {
        count = 3;
    }
    else if (is(Operation::creat) || memfd_create)
    {
        count = 2;
    }
    else if (is(Operation::openat))
    {
        count = 4;
    }
    else if (is(Operation::mmap2) || (Profile != lu::Profile::i386 && is(Operation::mmap)))
    {
        count = 6;
    }
    else if (is(Operation::vfork))
    {
        count = 0;
    }
    else if (is(Operation::sethostname))
    {
        count = 2;
    }
    else if (is(Operation::uname) || is(Operation::sysinfo))
    {
        count = 1;
    }
    else if (is(Operation::prlimit64))
    {
        count = 4;
    }
    else if (is(Operation::getrlimit) || is(Operation::ugetrlimit) || is(Operation::setrlimit))
    {
        count = 2;
    }
    else if (is(Operation::sched_getaffinity) || is(Operation::sched_setaffinity) || is(Operation::getcpu))
    {
        count = 3;
    }
    else if (is(Operation::sched_yield))
    {
        count = 0;
    }
    else if (
        is(Operation::link) || is(Operation::symlink) || is(Operation::getgroups) || is(Operation::setgroups)
        || is(Operation::getgroups32) || is(Operation::setgroups32)
    )
    {
        count = 2;
    }
    else if (
        is(Operation::symlinkat) || is(Operation::chown) || is(Operation::lchown) || is(Operation::fchown)
        || is(Operation::chown32) || is(Operation::lchown32) || is(Operation::fchown32)
    )
    {
        count = 3;
    }
    else if (is(Operation::linkat) || is(Operation::fchownat))
    {
        count = 5;
    }
    else if (is(Operation::utimensat) || is(Operation::utimensat_time64))
    {
        count = 4;
    }
    else if (is(Operation::statfs) || is(Operation::fstatfs))
    {
        count = 2;
    }
    else if (Codec::profile.word_bytes == 4 && (is(Operation::statfs64) || is(Operation::fstatfs64)))
    {
        count = 3;
    }
    else
    {
        return -38;
    }
    auto decoded = Bridge::decode_call_copying_stack(
        frame,
        count,
        [&](uptr address, std::span<u8> destination)
        { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
    );
    if (!decoded)
    {
        return -14;
    }
    const auto& a = decoded.value().arguments;
    if (is(Operation::inotify_add_watch) || is(Operation::inotify_rm_watch))
    {
        return native::inotify_watch(
            kernel,
            static_cast<i32>(a[0]),
            static_cast<uptr>(a[1] & Codec::word_mask),
            static_cast<u32>(a[2]),
            count == 2
        );
    }
    if (is(Operation::inotify_init) || is(Operation::inotify_init1))
    {
        using Flags = lu::OpenCodec<Profile>;
        const auto flags = count ? static_cast<u32>(a[0]) : 0;
        if (flags & ~(Flags::cloexec | Flags::nonblock))
        {
            return -22;
        }
        return native::inotify_init(
            kernel,
            process->credentials().uid,
            Codec::profile.big_endian,
            flags & Flags::cloexec,
            flags & Flags::nonblock
        );
    }
    if (is(Operation::fchmod) || is(Operation::fchown) || is(Operation::fchown32) || is(Operation::fsync)
        || is(Operation::fdatasync) || is(Operation::ioctl))
    {
        const auto pin = kernel.posix().pin(static_cast<i32>(a[0]));
        if (pin && (pin->flags & posix::o_PATH))
        {
            return -9;
        }
    }
    if (is(Operation::ioctl))
    {
        // Display, input and seat nodes (docs/modules/display-input.md): the
        // UAPI records are fixed-width and its request numbers are its own,
        // the same for both personalities; the native route answers.
        // A native module's file (docs/modules/module-files.md) takes the raw
        // request and argument word the same way; the module interprets them.
        const auto descriptor = static_cast<i32>(static_cast<u32>(a[0]));
        auto pin = kernel.posix().pin(descriptor);
        using Pipe = lu::PipeCodec<Profile>;
        const auto request_number = static_cast<u32>(a[1]);
        if (request_number == Pipe::fioclex || request_number == Pipe::fionclex)
        {
            const auto result = kernel.posix().fcntl(descriptor, posix::f_SETFD, request_number == Pipe::fioclex);
            return result ? 0 : -syscall::ErrnoMapper::errno_for(result.status());
        }
        if (pin && (pin->module_file || (pin->node && pin->node->display_node().kind != fs::DisplayNodeKind::none)))
        {
            const posix::PosixService::FileBinding binding(kernel.posix(), descriptor, &pin);
            hw::Syscall call{
                static_cast<uptr>(syscall::Number::ioctl),
                {static_cast<uptr>(static_cast<u32>(a[0])),
                 static_cast<uptr>(static_cast<u32>(a[1])),
                 static_cast<uptr>(a[2] & Codec::word_mask),
                 0,
                 0,
                 0}
            };
            return native(call, complete);
        }
        if (request_number == lu::UdpConstants<Profile>::siocatmark && (!pin || pin->native_tcp_handle))
        {
            if (!pin)
            {
                return -9;
            }
            // The transport rejects URG segments, so there is no receive mark.
            const std::array<u8, 4> mark{};
            return uaccess::copy_to_user(space, static_cast<uptr>(a[2] & Codec::word_mask), mark.data(), 4) ? 0 : -14;
        }
        if (request_number == Pipe::fionbio || request_number == Pipe::fionread)
        {
            if (!pin)
            {
                return -9;
            }
            auto* open = pin.get();
            std::array<u8, 4> bytes{};
            const auto address = static_cast<uptr>(a[2] & Codec::word_mask);
            // Linux takes FIONBIO on every open file, sockets and terminals
            // included; it is F_SETFL for the one flag.
            if (request_number == Pipe::fionbio)
            {
                if (!uaccess::copy_from_user(space, bytes.data(), address, 4))
                {
                    return -14;
                }
                open->flags.update(posix::o_NONBLOCK, lu::UnixPathCodec<Profile>::load(bytes) ? posix::o_NONBLOCK : 0);
                return 0;
            }
            if (open->desktop.kind == sched::DesktopKind::inotify)
            {
                lu::UnixPathCodec<Profile>::store(
                    bytes,
                    native::inotify_bytes(open->desktop.slot, open->desktop.generation)
                );
                return uaccess::copy_to_user(space, address, bytes.data(), 4) ? 0 : -14;
            }
            if (open->native_tcp_handle || open->native_udp_handle)
            {
                const net::ServiceScope gate;
                usize count = 0;
                if (open->native_tcp_handle)
                {
                    const auto stream = kernel.native_tcp().snapshot(open->native_tcp_handle);
                    if (!stream)
                    {
                        return -9;
                    }
                    if (const auto endpoint = stream.value().endpoint)
                    {
                        if (endpoint->kind == net::tcp::HandleKind::listener)
                        {
                            return -22;
                        }
                        const auto state = kernel.native_tcp().readiness(open->native_tcp_handle);
                        if (!state)
                        {
                            return -9;
                        }
                        count = state.value().readable_bytes;
                    }
                }
                else
                {
                    const auto head = kernel.native_udp().peek(open->native_udp_handle);
                    if (head)
                    {
                        count = head.value().payload.size();
                    }
                    else if (head.status().code() != StatusCode::would_block)
                    {
                        return -syscall::ErrnoMapper::errno_for(head.status());
                    }
                }
                lu::UnixPathCodec<Profile>::store(bytes, count);
                return uaccess::copy_to_user(space, address, bytes.data(), 4) ? 0 : -14;
            }
            if (open->pipe != sched::invalid_description)
            {
                const auto info = kernel.scheduler().pipe_readiness(open->pipe);
                if (!info)
                {
                    return -9;
                }
                lu::UnixPathCodec<Profile>::store(bytes, info.value().buffered);
                return uaccess::copy_to_user(space, address, bytes.data(), 4) ? 0 : -14;
            }
        }
        using Ioctl = lu::TtyIoctlCodec<Profile>;
        using TerminalOperation = sched::ConsoleControlOperation;
        // Interface and routing requests on a UDP or TCP socket; on any other
        // descriptor they fall through to the terminal path (ENOTTY).
        if (const auto request = lu::interface_ioctl(a[1]))
        {
            const auto* description = pin.get();
            // The interface is network service state: the request runs under
            // the network service gate (rank 13, class B: it copies user
            // memory), which a free ioctl does not hold otherwise (its family
            // is fd), as the link poller and the socket services do.
            const net::ServiceScope net_service{net::ServiceScope::Access::update};
            if (description
                && (description->native_udp_handle || description->native_tcp_handle || description->unix_endpoint
                    || description->unix_write_pipe != sched::invalid_description || description->route.socket))
            {
                bool ipv6 = false;
                if (description->native_udp_handle)
                {
                    const auto family = kernel.native_udp().family(description->native_udp_handle);
                    if (!family)
                    {
                        return -9;
                    }
                    ipv6 = family.value() == net::Family::ipv6;
                }
                else if (description->native_tcp_handle)
                {
                    const auto stream = kernel.native_tcp().snapshot(description->native_tcp_handle);
                    if (!stream)
                    {
                        return -9;
                    }
                    ipv6 = stream.value().family == net::Family::ipv6;
                }
                const auto result = native::linux_interface_ioctl<Profile>(
                    kernel.network_interface(),
                    process->credentials().euid == 0,
                    *request,
                    a[2] & Codec::word_mask,
                    [&](u64 address, std::span<u8> bytes)
                    { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
                    [&](u64 address, std::span<const u8> bytes)
                    { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); },
                    ipv6
                );
                if (!result)
                {
                    RouteNotifications<Profile>::publish(kernel);
                }
                return result;
            }
        }
        const auto fd = Ioctl::scalar_argument(a[0]);
        bool parked = false;
        const auto control = [&]<typename Wire>(std::optional<lu::TerminalIoctl> operation)
        {
            std::optional<TerminalOperation> selected;
            if (operation)
            {
                selected = static_cast<TerminalOperation>(*operation);
            }
            return console_control::dispatch<Wire>(
                fd,
                selected,
                a[2] & Codec::word_mask,
                [&](i32 descriptor) { return kernel.posix().terminal_descriptor(descriptor); },
                [&](const sched::TerminalSubject& subject, TerminalOperation operation)
                {
                    if (auto status = kernel.posix().terminal_check(subject, operation); !status)
                    {
                        return status;
                    }
                    return native::terminal_request_gate(kernel, pid, subject, operation, fd, parked);
                },
                [&](u64 address, std::span<u8> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
                [&](const sched::TerminalSubject& subject, const sched::TerminalRequest& request)
                { return kernel.posix().terminal_control(subject, request); },
                [&](u64 address, usize bytes)
                { return uaccess::user_range(space, static_cast<uptr>(address), bytes, true); },
                [&](u64 address, std::span<const u8> bytes)
                { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
            );
        };
        const auto result = [&]
        {
            if constexpr (Profile != lu::Profile::ppc)
            {
                using Extended = lu::TtyIoctlCodec<Profile, true>;
                if (const auto op = Extended::operation(a[1]))
                {
                    return control.template operator()<Extended>(op);
                }
            }
            return control.template operator()<Ioctl>(Ioctl::operation(a[1]));
        }();
        native::terminal_request_done(kernel);
        // A job-control park re-dispatches this call; nothing is published.
        if (parked)
        {
            complete = false;
        }
        return result;
    }
    // Internet sockets took the captured TCP/UDP route. SYS_GETSOCKOPT
    // on a Unix socket uses the same pinned operation as a direct call.
    if (legacy_socketcall && a[0] == 15)
    {
        using Unix = lu::UnixPathCodec<Profile>;
        std::array<u8, 20> bytes{};
        if (!Unix::range(a[1], bytes.size())
            || !uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[1]), bytes.size()))
        {
            return -14;
        }
        auto arguments = Unix::socketcall_options(bytes);
        if (!arguments)
        {
            return -22;
        }
        return native::unix_pathname<Profile>(
            kernel.posix(),
            kernel.scheduler(),
            *process,
            lu::UnixPathCall::getsockopt,
            arguments.value(),
            [](std::array<u64, 6> copied) -> Result<std::array<u64, 6>> { return copied; },
            [&](u64 address, std::span<u8> data)
            { return uaccess::copy_from_user(space, data.data(), static_cast<uptr>(address), data.size()); },
            [&](u64 address, std::span<const u8> data)
            { return uaccess::copy_to_user(space, static_cast<uptr>(address), data.data(), data.size()); },
            [&](u64 address, usize length)
            { return uaccess::user_range(space, static_cast<uptr>(address), length, true); }
        );
    }
    if (direct_message || (legacy_socketcall && (a[0] == 16 || a[0] == 17)))
    {
        const auto* caller = kernel.scheduler().current_thread();
        if (!caller || caller->owner != pid || caller->state != sched::ProcessState::running)
        {
            return -22;
        }
        std::array<u64, 3> arguments{};
        const bool receive = direct_message ? number == Messages::numbers.recvmsg : a[0] == 17;
        if (legacy_socketcall)
        {
            if (!Messages::range(a[1], 12))
            {
                return -14;
            }
            std::array<u8, 12> bytes{};
            if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[1]), bytes.size()))
            {
                return -14;
            }
            for (usize index = 0; index < arguments.size(); ++index)
            {
                arguments[index] = Messages::load(std::span<const u8>{bytes}.subspan(index * 4, 4));
            }
        }
        else
        {
            for (usize index = 0; index < arguments.size(); ++index)
            {
                arguments[index] = a[index];
            }
        }
        const auto result = unix_message(receive, arguments[0], arguments[1], arguments[2]);
        return receive ? result : send_result(result, arguments[2]);
    }
    if (memfd_create)
    {
        const u32 requested = static_cast<u32>(a[1]);
        if (requested & ~(0x7u | ((requested & 4) ? 0xfc000000u : 0u)))
        {
            return -22;
        }
        if (requested & 4)
        {
            return -95;
        }
        auto flags = Memfd::decode_flags(requested);
        if (!flags)
        {
            return -syscall::ErrnoMapper::errno_for(flags.status());
        }
        FixedString<256> name;
        if (auto copied = uaccess::copy_string(space, static_cast<uptr>(a[0]), name); !copied)
        {
            return copied.code() == StatusCode::overflow || copied.code() == StatusCode::name_too_long
                       ? -22
                       : -syscall::ErrnoMapper::errno_for(copied);
        }
        if (name.view().size() > 249)
        {
            return -22;
        }
        auto created = kernel.posix().memfd_create(name.view(), flags.value());
        return created ? static_cast<i64>(created.value()) : -syscall::ErrnoMapper::errno_for(created.status());
    }
    if (direct_socketpair || legacy_socketcall)
    {
        std::array<u64, 4> arguments{};
        if (legacy_socketcall)
        {
            // Linux socketcall selector 8 is SYS_SOCKETPAIR. Other selectors
            // remain unsupported and do not acquire socket resources.
            if (a[0] != 8)
            {
                return -38;
            }
            std::array<u8, 16> bytes{};
            if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[1]), bytes.size()))
            {
                return -14;
            }
            for (usize item = 0; item < arguments.size(); ++item)
            {
                for (usize byte = 0; byte < 4; ++byte)
                {
                    const usize shift = Codec::profile.big_endian ? 3 - byte : byte;
                    arguments[item] |= static_cast<u64>(bytes[item * 4 + byte]) << (8 * shift);
                }
            }
        }
        else
        {
            for (usize item = 0; item < arguments.size(); ++item)
            {
                arguments[item] = a[item];
            }
        }
        if (arguments[0] != 1)
        {
            return -97; // AF_UNIX only.
        }
        using Unix = lu::SocketPairCodec<Profile>;
        auto flags = Unix::decode_type(static_cast<u32>(arguments[1]));
        if (!flags || arguments[1] > 0xffffffffu)
        {
            return -22;
        }
        if (arguments[2] != 0)
        {
            return -93; // Protocol zero selects the default.
        }
        auto fds = kernel.posix().unix_socketpair(flags.value(), (arguments[1] & 15) == Unix::datagram);
        if (!fds)
        {
            return -syscall::ErrnoMapper::errno_for(fds.status());
        }
        const auto encoded = lu::PipeCodec<Profile>::encode(fds.value());
        if (!uaccess::copy_to_user(space, static_cast<uptr>(arguments[3]), encoded.data(), encoded.size()))
        {
            static_cast<void>(kernel.posix().close(fds.value()[0]));
            static_cast<void>(kernel.posix().close(fds.value()[1]));
            return -14;
        }
        return 0;
    }

    struct Thaw
    {
        sched::SchedulerState& scheduler;
        sched::ProcessId pid;
        sched::ThreadId tid{};

        ~Thaw()
        {
            if (tid)
            {
                scheduler.unfreeze(pid, tid);
            }
        }
    };

    if (credential_call || is(Operation::setgroups) || is(Operation::setgroups32) || is(Operation::getgroups)
        || is(Operation::getgroups32))
    {
        Thaw thaw{kernel.scheduler(), pid};
        if (changing_ids && process->live_count() > 1)
        {
            const auto tid = kernel.posix().gettid();
            if (!linux_credentials::freeze(kernel, pid, tid, complete))
            {
                return complete ? -3 : 0;
            }
            thaw.tid = tid;
        }
        if (credential_call)
        {
            const auto ids = process->credentials();
            const auto uid = ids.uid;
            const auto changed = linux_credentials::dispatch<Profile>(
                *process,
                *credential_call,
                a,
                [&](u64 address, std::span<const u8> bytes)
                { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
            );
            if (!changed && (ids.euid != process->credentials().euid || ids.egid != process->credentials().egid))
            {
                for (auto& thread : process->thread_records())
                {
                    thread.parent_death_signal = 0;
                }
            }
            if (!changed && uid != process->credentials().uid)
            {
                process->resources().nproc_exceeded = kernel.scheduler().exceeds_nproc(*process, false);
            }
            return changed;
        }
        if (const auto groups = linux_credentials::groups<Profile>(
                *process,
                number,
                a,
                [&](u64 address, std::span<u8> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
                [&](u64 address, std::span<const u8> bytes)
                { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
            ))
        {
            return *groups;
        }
    }
    if (is(Operation::rt_sigprocmask))
    {
        auto* thread = kernel.scheduler().current_thread();
        if (!thread || thread->owner != pid || thread->state != sched::ProcessState::running)
        {
            return -22;
        }
        return native::update_signal_mask<Profile>(
            thread->native_signal_mask,
            static_cast<i32>(a[0]),
            a[1],
            a[2],
            a[3],
            [&](u64 address, std::span<std::byte> bytes)
            { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
            [&](u64 address, std::span<const std::byte> bytes)
            { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
        );
    }
    if (is(Operation::set_robust_list) || is(Operation::get_robust_list))
    {
        return robust_registration<Profile>(kernel, pid, is(Operation::set_robust_list), a);
    }
    auto shared = [&](syscall::Number operation)
    {
        hw::Syscall call{static_cast<uptr>(operation), {}};
        for (usize i = 0; i < call.arguments.size(); ++i)
        {
            call.arguments[i] = static_cast<uptr>(a[i]);
        }
        return native(call, complete);
    };
    if (is(Operation::futex) || is(Operation::futex_time64))
    {
        const u32 operation = static_cast<u32>(a[1]);
        if (operation == 3 || operation == 131 || operation == 4 || operation == 132)
        {
            const bool compare = (operation & 127U) == 4;
            // REQUEUE's fourth input is a scalar, never a timeout. Only
            // CMP_REQUEUE needs input six; WAIT/WAKE keep four-input decoding.
            const auto tail = Bridge::decode_call_copying_stack(
                frame,
                compare ? 6 : 5,
                [&](uptr address, std::span<u8> destination)
                { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
            );
            if (!tail)
            {
                return -14;
            }
            const auto& arguments = tail.value().arguments;
            return native::futex_requeue(
                kernel,
                pid,
                {static_cast<uptr>(arguments[0]),
                 static_cast<uptr>(arguments[4]),
                 static_cast<u32>(arguments[2]),
                 static_cast<u32>(arguments[3]),
                 compare ? static_cast<u32>(arguments[5]) : 0U,
                 compare,
                 Codec::profile.big_endian,
                 operation & 128 ? native::FutexKeyDomain::private_address_space
                                 : native::FutexKeyDomain::anonymous_shared_operation}
            );
        }
        const bool wait_bitset = native::futex_wait_bitset(operation);
        const bool wake_bitset = (operation & ~128U) == 10;
        u32 mask = ~u32{0};
        if (operation == 5 || operation == 133 || wait_bitset || wake_bitset)
        {
            // O32 stacks the mask. Ordinary WAIT/WAKE must not touch that stack.
            const auto tail = Bridge::decode_call_copying_stack(
                frame,
                6,
                [&](uptr address, std::span<u8> destination)
                { return uaccess::copy_from_user(space, destination.data(), address, destination.size()); }
            );
            if (!tail)
            {
                return -14;
            }
            const auto& arguments = tail.value().arguments;
            if (wait_bitset || wake_bitset)
            {
                mask = static_cast<u32>(arguments[5]);
            }
            else
            {
                return native::futex_wake_operation(
                    kernel,
                    pid,
                    {static_cast<uptr>(arguments[0]),
                     static_cast<uptr>(arguments[4]),
                     static_cast<u32>(arguments[2]),
                     static_cast<u32>(arguments[3]),
                     static_cast<u32>(arguments[5]),
                     Codec::profile.big_endian,
                     operation & 128 ? native::FutexKeyDomain::private_address_space
                                     : native::FutexKeyDomain::anonymous_shared_operation}
                );
            }
        }
        else if (operation != 0 && operation != 1 && operation != 128 && operation != 129)
        {
            return -38;
        }
        native::FutexRequest request;
        request.operation =
            wait_bitset || (operation & ~128U) == 0 ? native::FutexOperation::wait : native::FutexOperation::wake;
        request.domain = operation & 128 ? native::FutexKeyDomain::private_address_space
                                         : native::FutexKeyDomain::anonymous_shared_operation;
        request.address = static_cast<uptr>(a[0]);
        request.value = static_cast<u32>(a[2]);
        request.big_endian = Codec::profile.big_endian;
        if (request.operation == native::FutexOperation::wait && a[3])
        {
            const auto format = Codec::profile.word_bytes == 8 || is(Operation::futex_time64)
                                    ? lu::TimeFormat::kernel_timespec
                                    : lu::TimeFormat::legacy_timespec;
            std::array<u8, 16> bytes{};
            const auto size = Codec::timespec_size(format);
            if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[3]), size))
            {
                return -14;
            }
            auto timeout = Codec::decode_timespec({bytes.data(), size}, format);
            if (!timeout || timeout.value().seconds < 0 || timeout.value().nanoseconds < 0
                || timeout.value().nanoseconds >= 1000000000)
            {
                return -22;
            }
            request.timeout = {timeout.value().seconds, timeout.value().nanoseconds};
            request.timed = true;
        }
        if (wait_bitset || wake_bitset)
        {
            return native::futex_bitset(kernel, pid, request, complete, mask, operation & 256);
        }
        return native::futex(kernel, pid, request, complete);
    }
    if (chmod_call)
    {
        return lu::ChmodCallAdapter<Profile>::execute(
            *chmod_call,
            std::span{a}.first(count),
            [&](u64 address, PathString& path) -> Status
            { return copy_pathname(space, static_cast<uptr>(address), path); },
            [&](lu::ChmodRequest request, std::string_view path) -> fs::ModeChangeResult
            {
                if (request.direct_fd)
                {
                    return kernel.posix().change_mode_fd(request.fd, request.permissions);
                }
                return kernel.posix().change_mode_at(request.fd, path, request.permissions, request.flags);
            }
        );
    }
    if (access_call)
    {
        return lu::AccessCallAdapter<Profile>::execute(
            *access_call,
            std::span{a}.first(count),
            [&](u64 address, PathString& path) -> Status
            { return copy_pathname(space, static_cast<uptr>(address), path); },
            [&](lu::AccessRequest request, std::string_view path) -> Status
            { return kernel.posix().faccessat(request.fd, path, request.mode, request.flags); }
        );
    }
    if (is(Operation::sched_yield))
    {
        return shared(syscall::Number::sched_yield);
    }
    if (is(Operation::umask))
    {
        hw::Syscall call{static_cast<uptr>(syscall::Number::umask), {static_cast<u32>(a[0])}};
        return native(call, complete);
    }
    // Linux pid_t (a tid here), unsigned int len and the mask pointer; getcpu's
    // two output pointers. The common handlers encode one native word.
    if (is(Operation::sched_getaffinity) || is(Operation::sched_setaffinity) || is(Operation::getcpu))
    {
        const auto native_number = is(Operation::getcpu)              ? syscall::Number::getcpu
                                   : is(Operation::sched_getaffinity) ? syscall::Number::sched_getaffinity
                                                                      : syscall::Number::sched_setaffinity;
        hw::Syscall call{static_cast<uptr>(native_number), {}};
        if (is(Operation::getcpu))
        {
            call.arguments = {static_cast<uptr>(a[0] & Codec::word_mask), static_cast<uptr>(a[1] & Codec::word_mask)};
        }
        else
        {
            call.arguments = {
                static_cast<uptr>(static_cast<u32>(a[0])),
                static_cast<uptr>(static_cast<u32>(a[1])),
                static_cast<uptr>(a[2] & Codec::word_mask)
            };
        }
        return native(call, complete);
    }
    if (is(Operation::mkdir) || is(Operation::mkdirat))
    {
        const bool relative = is(Operation::mkdirat);
        PathString path;
        const auto copied = copy_pathname(space, static_cast<uptr>(a[relative ? 1 : 0]), path);
        if (!copied)
        {
            return -syscall::ErrnoMapper::errno_for(copied);
        }
        const auto dirfd = relative ? static_cast<i32>(static_cast<u32>(a[0])) : posix::at_FDCWD;
        // Linux umode_t is unsigned short; mkdir admits only rwx and sticky.
        // Common creation applies umask and parent setgid inheritance once.
        const u32 mode = static_cast<u16>(a[relative ? 2 : 1]) & 01777u;
        const auto status = kernel.posix().mkdirat(dirfd, path.view(), mode);
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::getdents64))
    {
        using Directory = lu::DirectoryCodec<Profile>;
        const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
        const u32 requested = static_cast<u32>(a[2]);
        const usize capacity = requested < 4096 ? requested : 4096;
        usize written = 0;
        auto result = kernel.posix().enumerate_directory<posix::DirectoryPolicy::linux>(
            fd,
            [&](const fs::DirectoryEntry& entry, u64 cookie) -> Result<usize>
            {
                const usize size = Directory::record_size(entry.name.view().size());
                if (requested > 0x7fffffffU || size > capacity - written)
                {
                    return Status::invalid_argument("Linux directory output count too small");
                }
                const uptr address = static_cast<uptr>(a[1]);
                if (written > ~uptr{0} - address || !uaccess::user_range(space, address + written, size, true))
                {
                    return Status::fault("Linux directory output range");
                }
                std::array<u8, Directory::capacity> bytes;
                auto encoded = Directory::encode(entry, cookie, bytes);
                if (!encoded)
                {
                    return encoded.status();
                }
                if (!uaccess::copy_to_user(space, address + written, bytes.data(), size))
                {
                    return Status::fault("Linux directory output copy");
                }
                written += size;
                return size;
            },
            true
        );
        return result ? static_cast<i64>(result.value()) : -syscall::ErrnoMapper::errno_for(result.status());
    }
    if (is(Operation::sendfile) || is(Operation::sendfile64) || is(Operation::copy_file_range)
        || number == lu::LinuxNumbers<Profile>::splice)
    {
        sched::SchedulerState* splice = number == lu::LinuxNumbers<Profile>::splice ? &kernel.scheduler() : nullptr;
        const bool range = is(Operation::copy_file_range), wide = is(Operation::sendfile64);
        if constexpr (!std::is_void_v<FileCalls>)
        {
            return linux_file_io::linux_copy_file<Profile>(
                kernel.posix(),
                space,
                a,
                range,
                wide,
                [&](const auto& source, const auto& target, const auto& copy, usize size, u64 limit)
                { return FileCalls::copy(kernel, *process, source, target, copy, size, limit, complete); },
                splice
            );
        }
        return linux_file_io::linux_copy_file<Profile>(kernel.posix(), space, a, range, wide, splice);
    }
    if (is(Operation::preadv) || is(Operation::pwritev) || is(Operation::preadv2) || is(Operation::pwritev2))
    {
        const bool writing = is(Operation::pwritev) || is(Operation::pwritev2);
        const auto fd = static_cast<i32>(a[0]);
        const auto pinned = kernel.posix().pin(fd);
        if (!pinned || !(writing ? pinned->writable : pinned->readable))
        {
            return -9;
        }
        const auto decoded_vectors = linux_file_io::vector_request<Profile>(
            space,
            a,
            writing,
            is(Operation::preadv2) || is(Operation::pwritev2)
        );
        if (!decoded_vectors)
        {
            return decoded_vectors.status().code() == StatusCode::unsupported
                       ? -95
                       : linux_file_io::failure(decoded_vectors.status());
        }
        const auto& vector = decoded_vectors.value();
        if (pinned->pipe != sched::invalid_description || (!pinned->node && !pinned->native_shared_file))
        {
            if (vector.position)
            {
                return -29;
            }
            const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pinned);
            return shared(writing ? syscall::Number::writev : syscall::Number::readv);
        }
        if (!vector.size)
        {
            return 0;
        }
        if constexpr (!std::is_void_v<FileCalls>)
        {
            return FileCalls::vectors(kernel, *process, pinned, fd, vector, complete);
        }
        linux_file_io::ProcessAccess access{kernel.posix(), process->resources(), fd, pinned.get()};
        linux_file_io::Unbounded slice{};
        vector.configure(slice.progress);
        bool blocked{};
        const auto result = linux_file_io::vectored_rw(
            access,
            writing,
            fd,
            std::span<const native::PipeVector>{vector.vectors.entries.data(), vector.vectors.count},
            blocked,
            slice,
            vector.position,
            vector.limit
        );
        if (result > 0 && writing && pinned->node
            && (vector.flags & (linux_file_io::rwf_dsync | linux_file_io::rwf_sync)))
        {
            if (auto status = pinned->node->sync(); !status)
            {
                return linux_file_io::failure(status);
            }
        }
        return result;
    }
    if (is(Operation::pread64) || is(Operation::pwrite64) || is(Operation::lseek) || is(Operation::_llseek))
    {
        const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
        const auto pinned = kernel.posix().pin(fd);
        auto* open = pinned.get();
        if (open && (open->flags & posix::o_PATH))
        {
            return -9;
        }
        if (is(Operation::pwrite64) && open && open->writable && open->control.kind == fs::ControlNodeKind::cpu_online)
        {
            return native::cpu_control_write(
                kernel,
                pid,
                open->control.index,
                static_cast<uptr>(a[1] & Codec::word_mask),
                static_cast<usize>(a[2] & Codec::word_mask),
                complete
            );
        }
        const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pinned);
        // A module handles positioned I/O through the native dispatcher.
        if (open && open->module_file)
        {
            if (is(Operation::lseek) || is(Operation::_llseek))
            {
                const u32 whence = static_cast<u32>(a[is(Operation::_llseek) ? 4 : 2]);
                if (whence > 2)
                {
                    return -22;
                }
                if (is(Operation::_llseek))
                {
                    const u64 position = 0;
                    if (!uaccess::copy_to_user(
                            space,
                            static_cast<uptr>(a[3] & Codec::word_mask),
                            &position,
                            sizeof(position)
                        ))
                    {
                        return -14;
                    }
                }
                return 0;
            }
            constexpr usize first = Codec::profile.aligned_64bit_pairs ? 4 : 3;
            const auto offset = Codec::decode_argument64(decoded.value(), first);
            if (!offset || static_cast<i64>(offset.value()) < 0)
            {
                return -22;
            }
            hw::Syscall call{
                static_cast<uptr>(is(Operation::pwrite64) ? syscall::Number::pwrite64 : syscall::Number::pread64),
                {static_cast<uptr>(static_cast<u32>(a[0])),
                 static_cast<uptr>(a[1] & Codec::word_mask),
                 static_cast<uptr>(a[2] & Codec::word_mask),
                 static_cast<uptr>(offset.value()),
                 0,
                 0}
            };
            return native(call, complete);
        }
        if constexpr (!std::is_same_v<decltype(OffsetCall), std::nullptr_t>)
        {
            return OffsetCall(
                kernel,
                *process,
                pinned,
                fd,
                decoded.value(),
                is(Operation::lseek) || is(Operation::_llseek),
                is(Operation::_llseek),
                is(Operation::pwrite64),
                complete
            );
        }
        linux_file_io::ProcessAccess file_access{kernel.posix(), process->resources(), fd, open};
        if (is(Operation::lseek) || is(Operation::_llseek))
        {
            return linux_file_io::linux_lseek<Profile>(file_access, is(Operation::_llseek), decoded.value());
        }
        return linux_file_io::linux_positioned_io<Profile>(file_access, is(Operation::pwrite64), decoded.value());
    }
    if (is(Operation::ftruncate) || is(Operation::ftruncate64) || is(Operation::truncate) || is(Operation::truncate64))
    {
        const bool wide = Codec::profile.word_bytes == 8 || is(Operation::ftruncate64) || is(Operation::truncate64);
        u64 length = a[1];
        if (wide)
        {
            constexpr usize first = Codec::profile.aligned_64bit_pairs ? 2 : 1;
            const auto decoded_length = Codec::decode_argument64(decoded.value(), first);
            if (!decoded_length)
            {
                return -22;
            }
            length = decoded_length.value();
            if (length > 0x7fffffffffffffffULL)
            {
                return -22;
            }
        }
        else if (static_cast<i32>(static_cast<u32>(length)) < 0)
        {
            return -22;
        }
        if (length > static_cast<u64>(~usize{0}))
        {
            return -static_cast<i64>(*Codec::errno_number(lu::Error::e_overflow));
        }
        Status status;
        if (is(Operation::ftruncate) || is(Operation::ftruncate64))
        {
            const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
            if constexpr (!std::is_void_v<FileCalls>)
            {
                return FileCalls::ftruncate(kernel, *process, fd, static_cast<usize>(length), complete);
            }
            status = kernel.posix().ftruncate(fd, static_cast<usize>(length));
        }
        else
        {
            PathString path;
            if (status = copy_pathname(space, static_cast<uptr>(a[0]), path); !status)
            {
                return -syscall::ErrnoMapper::errno_for(status);
            }
            if constexpr (!std::is_void_v<FileCalls>)
            {
                return FileCalls::truncate(kernel, *process, path.view(), static_cast<usize>(length), complete);
            }
            status = kernel.posix().truncate(path.view(), static_cast<usize>(length));
        }
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::select) || is(Operation::_newselect) || is(Operation::pselect6) || is(Operation::pselect6_time64))
    {
        using Select = lu::SelectCodec<Profile>;
        using Poll = lu::PollCodec<Profile>;
        const bool precise = is(Operation::pselect6) || is(Operation::pselect6_time64);
        std::array<u64, 5> arguments{a[0], a[1], a[2], a[3], a[4]};
        if constexpr (Select::old_select)
        {
            if (is(Operation::select))
            {
                std::array<u8, Select::old_argument_bytes> bytes{};
                if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[0]), bytes.size()))
                {
                    return -14;
                }
                arguments = Select::old_arguments(bytes);
            }
        }
        u64 mask_pointer{}, mask_size{};
        if (precise && a[5])
        {
            std::array<u8, Select::signal_argument_bytes> bytes{};
            if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[5]), bytes.size()))
            {
                return -14;
            }
            mask_pointer = Poll::word(std::span{bytes}.first(Select::word_bytes));
            mask_size = Poll::word(std::span{bytes}.subspan(Select::word_bytes));
        }
        native::SelectRequest request{};
        auto& readiness = request.readiness;
        readiness.big_endian = Codec::profile.big_endian;
        request.sets.word_bytes = Select::word_bytes;
        const auto format = Codec::profile.word_bytes == 8 || is(Operation::pselect6_time64)
                                ? lu::TimeFormat::kernel_timespec
                                : lu::TimeFormat::legacy_timespec;
        const auto time_bytes = precise ? Codec::timespec_size(format) : 2 * Select::word_bytes;
        lu::Timespec interval{};
        if (arguments[4])
        {
            std::array<u8, 16> bytes{};
            if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(arguments[4]), time_bytes))
            {
                return -14;
            }
            auto time = precise ? Codec::decode_timespec({bytes.data(), time_bytes}, format)
                                : Select::timeval({bytes.data(), time_bytes});
            if (!time || time.value().seconds < 0)
            {
                return -22;
            }
            interval = time.value();
            readiness.immediate = !interval.seconds && !interval.nanoseconds;
            readiness.timed = !readiness.immediate;
        }
        if (readiness.timed)
        {
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return -syscall::ErrnoMapper::errno_for(now.status());
            }
            const auto end = Poll::end_time(now.value(), interval);
            const auto deadline = lu::linux_sleep_deadline(0, {end.seconds, end.nanoseconds}, true);
            readiness.timeout = {static_cast<i64>(deadline / 1000000000), static_cast<i64>(deadline % 1000000000)};
            readiness.absolute = true;
            readiness.timeout_output = {
                static_cast<uptr>(arguments[4]),
                end,
                static_cast<u8>(time_bytes / 2),
                Codec::profile.big_endian,
                precise ? native::PollTimeoutFormat::timespec : native::PollTimeoutFormat::timeval
            };
        }
        native::PollSignalMaskScope mask_scope{kernel, pid, complete};
        if (mask_pointer)
        {
            using Mask = native::SignalMaskCodec<Profile>;
            if (mask_size != Mask::bytes)
            {
                return -22;
            }
            std::array<std::byte, Mask::bytes> mask{};
            if (!uaccess::copy_from_user(space, mask.data(), static_cast<uptr>(mask_pointer), mask.size()))
            {
                return -14;
            }
            if (const auto result = mask_scope.begin(Mask::sanitize(Mask::decode(mask))); result)
            {
                return result;
            }
        }
        auto failed_select = [&](i64 error)
        {
            if (readiness.timeout_output.address)
            {
                if (auto now = arch::monotonic_nanoseconds(); now)
                {
                    native::finish_poll_timeout(space, readiness.timeout_output, now.value());
                }
            }
            return error;
        };
        const auto count = std::bit_cast<i32>(static_cast<u32>(arguments[0]));
        if (count < 0)
        {
            return failed_select(-22);
        }
        // Linux clamps to its allocated fdtable, not RLIMIT or libc FD_SETSIZE.
        request.sets.count =
            static_cast<usize>(count) > sched::max_process_fds ? sched::max_process_fds : static_cast<usize>(count);
        const auto bytes_count = Select::mask_bytes(request.sets.count);
        for (usize set = 0; set < request.sets.output.size(); ++set)
        {
            request.sets.output[set] = static_cast<uptr>(arguments[set + 1]);
            if (!bytes_count || !request.sets.output[set])
            {
                continue;
            }
            std::array<u8, Select::max_mask_bytes> bytes{};
            if (!uaccess::copy_from_user(space, bytes.data(), request.sets.output[set], bytes_count))
            {
                return failed_select(-14);
            }
            request.sets.interests[set] =
                Select::mask(std::span<const u8>{bytes}.first(bytes_count), request.sets.count);
        }
        return native::begin_select(kernel, pid, request, complete);
    }
    if ((is(Operation::nanosleep) || is(Operation::nanosleep_time32))
        || (is(Operation::clock_nanosleep) || is(Operation::clock_nanosleep_time32))
        || is(Operation::clock_nanosleep_time64))
    {
        const bool clock_sleep = !(is(Operation::nanosleep) || is(Operation::nanosleep_time32));
        const i32 clock = clock_sleep ? static_cast<i32>(static_cast<u32>(a[0])) : 1;
        const bool absolute = clock_sleep && (static_cast<u32>(a[1]) & 1U);
        if (clock == 4 || clock == 5 || clock == 6)
        {
            return -95;
        }
        const bool review = cpu_clock(clock) || (clock == 11 && absolute);
        const bool alarm = clock == 8 || clock == 9;
        if (!review && !alarm && clock != 1 && clock != 7 && clock != 11 && (clock != 0 || absolute))
        {
            return -22;
        }
        const auto format = Codec::profile.word_bytes == 8 || is(Operation::clock_nanosleep_time64)
                                ? lu::TimeFormat::kernel_timespec
                                : lu::TimeFormat::legacy_timespec;
        std::array<u8, 16> bytes{};
        const auto size = Codec::timespec_size(format);
        if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(a[clock_sleep ? 2 : 0]), size))
        {
            return -14;
        }
        auto request = Codec::decode_timespec({bytes.data(), size}, format);
        if (!request || request.value().seconds < 0)
        {
            return -22;
        }
        if (alarm)
        {
            // The caller has no wake-alarm capability, just as for timerfd.
            return static_cast<u32>(a[1]) & ~1u ? -22 : -1;
        }
        auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return -syscall::ErrnoMapper::errno_for(now.status());
        }
        const auto sample = review ? sleep_sample(kernel.scheduler(), pid, clock) : std::optional<u64>{now.value()};
        if (!sample)
        {
            return clock == 11 ? -5 : -22;
        }
        const auto deadline = lu::linux_sleep_deadline(*sample, request.value(), absolute);
        std::optional<u64> probe;
        if (review && deadline > *sample)
        {
            probe = clock_review(now.value(), deadline - *sample);
        }
        const posix::ClockTime target{static_cast<i64>(deadline / 1000000000), static_cast<i64>(deadline % 1000000000)};
        auto status = native::begin_sleep(kernel, pid, *sample, target, true, complete, probe);
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::pipe) || is(Operation::pipe2))
    {
        using Pipes = lu::PipeCodec<Profile>;
        const bool registers = Pipes::register_pair && is(Operation::pipe);
        auto flags = Pipes::decode_flags(is(Operation::pipe2) ? static_cast<u32>(a[1]) : 0);
        if (!flags)
        {
            return -22;
        }
        const auto output = static_cast<uptr>(a[0]);
        // Linux reserves resources before copyout. Common admission preserves
        // global ENFILE and per-process EMFILE precedence over output EFAULT.
        auto fds = kernel.posix().pipe(flags.value());
        if (!fds)
        {
            return -syscall::ErrnoMapper::errno_for(fds.status());
        }
        if (registers)
        {
            // Linux sysm_pipe/musl MIPS assembly uses v0/v1, not a user pointer.
            // Normal completion subsequently writes v0 and a3, preserving v1.
            frame.registers[3] = static_cast<uptr>(fds.value()[1]);
            return fds.value()[0];
        }
        const auto bytes = Pipes::encode(fds.value());
        if (!uaccess::copy_to_user(space, output, bytes.data(), bytes.size()))
        {
            static_cast<void>(kernel.posix().close(fds.value()[0]));
            static_cast<void>(kernel.posix().close(fds.value()[1]));
            return -14;
        }
        return 0;
    }
    if (is(Operation::dup) || is(Operation::dup2) || is(Operation::dup3) || is(Operation::fcntl)
        || is(Operation::fcntl64))
    {
        using Flags = lu::OpenCodec<Profile>;
        const auto fd = static_cast<i32>(a[0]);
        const auto argument = static_cast<u32>(a[2]);
        const auto target = static_cast<i32>(a[1]);
        const auto capacity = static_cast<u32>(process->resources().limits.descriptors());
        // Linux dup3 validates flags and equality before looking up oldfd.
        if (is(Operation::dup3) && ((argument & ~Flags::cloexec) || fd == target))
        {
            return -22;
        }
        auto pinned = kernel.scheduler().pin_descriptor(process->resources(), fd, true);
        const auto* description = pinned.get();
        if (!description)
        {
            return -9;
        }
        auto result_value = [](const auto& result) -> i64
        { return result ? static_cast<i64>(result.value()) : -syscall::ErrnoMapper::errno_for(result.status()); };
        if (is(Operation::dup))
        {
            return result_value(kernel.posix().duplicate(fd));
        }
        if (is(Operation::dup2) || is(Operation::dup3))
        {
            if (static_cast<u32>(target) >= capacity && target != fd)
            {
                return -9;
            }
            return result_value(kernel.posix().duplicate_to(
                fd,
                target,
                is(Operation::dup3) && (argument & Flags::cloexec) ? posix::o_CLOEXEC : 0
            ));
        }
        const auto command = static_cast<u32>(a[1]);
        if ((description->flags & posix::o_PATH) && command > 3 && command != 1030)
        {
            return -9;
        }
        using Locks = native::RecordLockCodec<Profile>;
        if (Locks::matches(command, is(Operation::fcntl64)))
        {
            const auto address = static_cast<uptr>(a[2] & Codec::word_mask);
            return Locks::run(
                kernel.scheduler(),
                kernel.posix(),
                *process,
                pinned,
                fd,
                command,
                complete,
                [&](std::span<u8> data) { return uaccess::copy_from_user(space, data.data(), address, data.size()); },
                [&](std::span<const u8> data)
                { return uaccess::copy_to_user(space, address, data.data(), data.size()); },
                [&]
                {
                    if constexpr (!std::is_void_v<FileCalls>)
                    {
                        return [&](const sched::PinnedDescription& pin, const auto& data)
                        {
                            return FileCalls::template relative<
                                Profile>(kernel, *process, pin, fd, command, address, data, complete);
                        };
                    }
                    else
                    {
                        return nullptr;
                    }
                }()
            );
        }
        switch (command)
        {
            case 0:    // F_DUPFD
            case 1030: // F_DUPFD_CLOEXEC
                if (argument >= capacity)
                {
                    return -22;
                }
                return result_value(
                    kernel.posix().duplicate(fd, static_cast<i32>(argument), command == 1030 ? posix::o_CLOEXEC : 0)
                );
            case 1: // F_GETFD
            case 2: // F_SETFD: only the low FD_CLOEXEC bit has meaning.
                return result_value(kernel.posix().fcntl(fd, command, argument));
            case 3: // F_GETFL does not expose create/truncate/exclusive/CLOEXEC bits.
                return Flags::status_flags(*description);
            case 4:
            { // F_SETFL: access and creation flags are immutable/ignored.
                if (argument & (Flags::direct | Flags::noatime | Flags::asynchronous))
                {
                    return -22; // These selected mutable capabilities remain unsupported.
                }
                const u32 flags = ((argument & Flags::append) ? posix::o_APPEND : 0)
                                  | ((argument & Flags::nonblock) ? posix::o_NONBLOCK : 0);
                return result_value(kernel.posix().fcntl(fd, posix::f_SETFL, flags));
            }
            case 1031: // F_SETPIPE_SZ
            case 1032: // F_GETPIPE_SZ
                if (description->unix_write_pipe != sched::invalid_description)
                {
                    return -9;
                }
                return result_value(kernel.scheduler().pipe_size(
                    description->pipe,
                    command == 1031 ? std::optional<u32>{argument} : std::nullopt
                ));
            case Memfd::f_add_seals:
            case Memfd::f_get_seals:
            {
                const auto handle = description->native_shared_file ? description->native_shared_file
                                                                    : kernel.vfs().shm_file(description->node);
                auto* files = kernel.scheduler().shared_memory_files();
                if (!handle || !files)
                {
                    return -22;
                }
                if (command == Memfd::f_get_seals)
                {
                    auto info = files->info(handle);
                    return info ? static_cast<i64>(info.value().seals)
                                : -syscall::ErrnoMapper::errno_for(info.status());
                }
                if (!description->writable)
                {
                    return -1;
                }
                if (!Memfd::decode_seals(argument & ~Memfd::f_seal_future_write))
                {
                    return -22;
                }
                const auto status = files->add_linux_seals(handle, argument);
                return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
            }
            default:
                return -22; // No pointer/locking command is interpreted as a scalar.
        }
    }
    if (is(Operation::getcwd))
    {
        auto current = kernel.posix().current_directory();
        if (!current)
        {
            return -syscall::ErrnoMapper::errno_for(current.status());
        }
        const auto path = current.value().view();
        const usize bytes = path.size() + 1;
        if (a[1] < bytes)
        {
            return -34; // Linux ERANGE, including a zero syscall buffer size.
        }
        // Validate/copy only the returned NUL-terminated path, not unused tail
        // capacity. Linux's raw syscall returns its size including the NUL.
        if (!uaccess::copy_to_user(space, static_cast<uptr>(a[0]), path.data(), bytes))
        {
            return -14;
        }
        return static_cast<i64>(bytes);
    }
    if (is(Operation::link))
    {
        return shared(syscall::Number::link);
    }
    if (is(Operation::symlink))
    {
        return shared(syscall::Number::symlink);
    }
    if (is(Operation::symlinkat))
    {
        return shared(syscall::Number::symlinkat);
    }
    if (is(Operation::linkat))
    {
        // Linux AT_SYMLINK_FOLLOW and AT_EMPTY_PATH are the only flags.
        if (static_cast<u32>(a[4]) & ~(0x400U | posix::at_EMPTY_PATH))
        {
            return -22;
        }
        return shared(syscall::Number::linkat);
    }
    if (is(Operation::chown) || is(Operation::lchown) || is(Operation::fchown) || is(Operation::chown32)
        || is(Operation::lchown32) || is(Operation::fchown32) || is(Operation::fchownat))
    {
        return linux_chown<Profile>(kernel, space, number, a);
    }
    if (is(Operation::utimensat) || is(Operation::utimensat_time64))
    {
        return linux_utimensat<Profile>(
            kernel,
            space,
            a,
            is(Operation::utimensat_time64) || Codec::profile.word_bytes == 8
        );
    }
    if (is(Operation::statfs) || is(Operation::fstatfs) || is(Operation::statfs64) || is(Operation::fstatfs64))
    {
        return linux_statfs<Profile>(
            kernel,
            space,
            is(Operation::fstatfs) || is(Operation::fstatfs64),
            is(Operation::statfs64) || is(Operation::fstatfs64),
            a
        );
    }
    if (is(Operation::sethostname))
    {
        if (kernel.posix().euid())
        {
            return -1;
        }
        const u32 size = a[1];
        std::array<char, 64> name{};
        if (size > name.size())
        {
            return -22;
        }
        if (size && !uaccess::copy_from_user(space, name.data(), a[0], size))
        {
            return -14;
        }
        auto status = kernel.posix().sethostname({name.data(), size});
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::uname))
    {
        return linux_uname<Profile>(kernel, space, static_cast<uptr>(a[0]));
    }
    if (is(Operation::sysinfo))
    {
        return linux_sysinfo<Profile>(kernel, space, static_cast<uptr>(a[0]));
    }
    for (const auto operation :
         {Operation::prlimit64, Operation::getrlimit, Operation::ugetrlimit, Operation::setrlimit})
    {
        if (is(operation))
        {
            return linux_resource_limit<Profile>(kernel, *process, space, operation, a);
        }
    }
    if (is(Operation::vfork))
    {
        return linux_vfork<Profile>(kernel, pid, 0, [&] { return shared(syscall::Number::fork); });
    }
    if (is(Operation::chdir))
    {
        return shared(syscall::Number::chdir);
    }
    if (is(Operation::fchdir))
    {
        return shared(syscall::Number::fchdir);
    }
    if (is(Operation::unlink))
    {
        return shared(syscall::Number::unlink);
    }
    if (is(Operation::rmdir))
    {
        return shared(syscall::Number::rmdir);
    }
    if (is(Operation::unlinkat))
    {
        return shared(syscall::Number::unlinkat);
    }
    if (is(Operation::rename))
    {
        return shared(syscall::Number::rename);
    }
    if (is(Operation::renameat))
    {
        return shared(syscall::Number::renameat);
    }
    if (is(Operation::renameat2))
    {
        // The fifth Linux argument is an unsigned int, including the O32
        // stack word. No file system here can exchange names or leave a
        // whiteout.
        const u32 flags = static_cast<u32>(a[4]);
        constexpr u32 no_replace = 1, exchange = 2, whiteout = 4;
        if (flags & ~(no_replace | exchange | whiteout))
        {
            return -22;
        }
        if ((flags & exchange) && (flags & (no_replace | whiteout)))
        {
            return -22;
        }
        if (flags & ~no_replace)
        {
            return -22;
        }
        hw::Syscall call{static_cast<uptr>(syscall::Number::renameat2), {}};
        for (usize i = 0; i < 4; ++i)
        {
            call.arguments[i] = static_cast<uptr>(a[i]);
        }
        call.arguments[4] = flags;
        return native(call, complete);
    }
    if (is(Operation::readlink) || is(Operation::readlinkat))
    {
        const bool relative = is(Operation::readlinkat);
        const usize length_slot = relative ? 3 : 2;
        // Linux's syscall parameter is int even where musl accepts size_t.
        const i32 capacity = static_cast<i32>(a[length_slot]);
        if (capacity <= 0)
        {
            return -22;
        }
        hw::Syscall call{static_cast<uptr>(relative ? syscall::Number::readlinkat : syscall::Number::readlink), {}};
        for (usize i = 0; i < call.arguments.size(); ++i)
        {
            call.arguments[i] = static_cast<uptr>(a[i]);
        }
        call.arguments[length_slot] = static_cast<u32>(capacity);
        return native(call, complete);
    }
    if (is(Operation::getpid))
    {
        return shared(syscall::Number::getpid);
    }
    if (is(Operation::getppid))
    {
        return shared(syscall::Number::getppid);
    }
    std::optional<syscall::Number> session_operation;
    if (is(Operation::setpgid))
    {
        session_operation = syscall::Number::setpgid;
    }
    else if (is(Operation::getpgid))
    {
        session_operation = syscall::Number::getpgid;
    }
    else if (is(Operation::getpgrp))
    {
        session_operation = syscall::Number::getpgrp;
    }
    else if (is(Operation::setsid))
    {
        session_operation = syscall::Number::setsid;
    }
    else if (is(Operation::getsid))
    {
        session_operation = syscall::Number::getsid;
    }
    if (session_operation)
    {
        hw::Syscall call{static_cast<uptr>(*session_operation), {}};
        // Linux pid_t is signed 32-bit even for LP64 syscalls. Ignore upper
        // register bits, then extend the selected value to the native word.
        // Unused arguments stay zero rather than inheriting register garbage.
        for (usize index = 0; index < count; ++index)
        {
            call.arguments[index] = static_cast<uptr>(static_cast<i64>(static_cast<i32>(static_cast<u32>(a[index]))));
        }
        return native(call, complete);
    }
    // Leaders and peers use the scheduler's common non-reused task-ID domain.
    if (is(Operation::gettid))
    {
        return shared(syscall::Number::gettid);
    }
    auto identity = [&](Operation old_call, Operation wide_call, syscall::Number native_call) -> i64
    {
        // The shared native boundary verifies the current caller before
        // reading canonical PCB identity. Legacy getters use Linux high2low.
        const auto value = shared(native_call);
        if (value < 0)
        {
            return value;
        }
        if (is(old_call) && Codec::syscall_number(wide_call))
        {
            return value > 65535 ? 65534 : value;
        }
        return value;
    };
    if (is(Operation::getuid) || is(Operation::getuid32))
    {
        return identity(Operation::getuid, Operation::getuid32, syscall::Number::getuid);
    }
    if (is(Operation::geteuid) || is(Operation::geteuid32))
    {
        return identity(Operation::geteuid, Operation::geteuid32, syscall::Number::geteuid);
    }
    if (is(Operation::getgid) || is(Operation::getgid32))
    {
        return identity(Operation::getgid, Operation::getgid32, syscall::Number::getgid);
    }
    if (is(Operation::getegid) || is(Operation::getegid32))
    {
        return identity(Operation::getegid, Operation::getegid32, syscall::Number::getegid);
    }
    if (is(Operation::fork))
    {
        return shared(syscall::Number::fork);
    }
    if (is(Operation::clone) || number == lu::LinuxNumbers<Profile>::clone3)
    {
        const bool versioned = number == lu::LinuxNumbers<Profile>::clone3;
        bool clear_handlers = false;
        if (versioned)
        {
            if (const auto error = decode_clone3<Profile>(space, decoded.value(), clear_handlers))
            {
                return error;
            }
        }
        // Native O32 entry rejects a stack whose 32-bit SP+32 is negative.
        // Its individual stack-word faults become zero, unlike generic copies.
        if constexpr (Profile == lu::Profile::mips)
        {
            if ((static_cast<u32>(frame.sp) + u32{32}) & 0x80000000U)
            {
                return -14;
            }
        }
        constexpr u64 child_exit_signal = Profile == lu::Profile::mips || Profile == lu::Profile::mips64 ? 18 : 17;
        const u32 flags = static_cast<u32>(a[0]);
        constexpr u32 pidfd = 0x1000, new_mount = 0x20000, new_user = 0x10000000, new_pid = 0x20000000;
        if (((flags & clone_flags::thread) && (!(flags & clone_flags::sighand) || (flags & (new_user | new_pid))))
            || ((flags & clone_flags::sighand) && !(flags & clone_flags::vm))
            || ((flags & clone_flags::fs) && (flags & (new_mount | new_user)))
            || ((flags & pidfd)
                && ((flags & clone_flags::detached) || (!versioned && (flags & clone_flags::parent_settid)))))
        {
            return -22;
        }
        constexpr u32 vfork = 0x4000;
        const u32 base =
            flags & ~(clone_flags::child_settid | clone_flags::child_cleartid | clone_flags::parent_settid | pidfd);
        if (base == child_exit_signal || base == (vfork | child_exit_signal)
            || base == (clone_flags::vm | vfork | child_exit_signal))
        {
            auto args = decoded.value();
            if (!versioned && base != flags)
            {
                auto full = Bridge::decode_call_copying_stack(
                    frame,
                    5,
                    [&](uptr address, std::span<u8> bytes)
                    { return uaccess::copy_from_user(space, bytes.data(), address, bytes.size()); }
                );
                if (!full)
                {
                    return -14;
                }
                args = full.value();
            }
            constexpr usize child_slot = Profile == lu::Profile::x86_64 || Profile == lu::Profile::loongarch64 ? 3 : 4;
            fork_attributes[smp::current_cpu()] = {
                static_cast<uptr>(args.arguments[child_slot]),
                !!(flags & clone_flags::child_settid),
                !!(flags & clone_flags::child_cleartid),
                clear_handlers,
                static_cast<uptr>(args.arguments[versioned ? 5 : 2]),
                !!(flags & pidfd)
            };
            const auto child = linux_vfork<Profile>(
                kernel,
                pid,
                static_cast<uptr>(a[1]),
                [&] { return shared(syscall::Number::fork); },
                (flags & clone_flags::vm) != 0
            );
            static_cast<void>(take_fork_attributes());
            if (child > 0 && (flags & clone_flags::parent_settid))
            {
                std::array<u8, 4> bytes{};
                lu::UnixPathCodec<Profile>::store(bytes, child);
                static_cast<void>(uaccess::copy_to_user(space, args.arguments[2], bytes.data(), bytes.size()));
            }
            return child;
        }
        if ((flags & clone_flags::shared_group) != clone_flags::shared_group || (flags & ~clone_flags::supported))
        {
            return -38;
        }
        auto arguments = [&]() -> Result<lu::Call>
        {
            if (versioned)
            {
                return decoded.value();
            }
            if constexpr (Profile != lu::Profile::mips)
            {
                return Bridge::decode_call(frame, 5);
            }
            else
            {
                auto result = Bridge::decode_call(frame, 4);
                if (!result)
                {
                    return result;
                }
                std::array<u8, 4> word{};
                const u32 source = static_cast<u32>(frame.sp) + u32{16};
                if (uaccess::copy_from_user(space, word.data(), source, word.size()))
                {
                    for (usize i = 0; i < 4; ++i)
                    {
                        result.value().arguments[4] |= static_cast<u64>(word[i])
                                                       << (8 * (Codec::profile.big_endian ? 3 - i : i));
                    }
                }
                result.value().argument_count = 5;
                return result;
            }
        }();
        if (!arguments)
        {
            return -14;
        }
        return clone_thread<Profile>(kernel, pid, frame, arguments.value(), std::forward<PrepareThread>(prepare));
    }
    if ((is(Operation::execve) || is(Operation::execveat)) && process->resources().nproc_exceeded)
    {
        if (kernel.scheduler().exceeds_nproc(*process, false))
        {
            return -11;
        }
        process->resources().nproc_exceeded = false;
    }
    if (is(Operation::execve))
    {
        hw::Syscall call{
            static_cast<uptr>(syscall::Number::execve),
            {static_cast<uptr>(a[0]), static_cast<uptr>(a[1]), static_cast<uptr>(a[2])}
        };
        return native(call, complete);
    }
    if (is(Operation::execveat))
    {
        const u32 flags = a[4];
        if (flags & ~(posix::at_EMPTY_PATH | posix::at_SYMLINK_NOFOLLOW))
        {
            return -22;
        }
        // Keep the native ABI unchanged. Only Linux exec consumes the extra slots.
        hw::Syscall call{
            static_cast<uptr>(syscall::Number::execve),
            {static_cast<uptr>(a[1]),
             static_cast<uptr>(a[2]),
             static_cast<uptr>(a[3]),
             static_cast<uptr>(a[0]),
             flags,
             1}
        };
        return native(call, complete);
    }
    if (is(Operation::wait4))
    {
        // Linux pid_t/options remain 32-bit scalars on LP64. WNOHANG 1,
        // WUNTRACED 2 and WCONTINUED 8.
        const u32 options = static_cast<u32>(a[2]);
        const i32 selector = static_cast<i32>(a[0]);
        if (options & ~11U)
        {
            return -22;
        }
        if (selector == (-2147483647 - 1))
        {
            return -3;
        }
        native::ChildWaitRequest
            request{selector, static_cast<uptr>(a[1]), (options & 1U) != 0, false, Codec::profile.big_endian};
        // Selector 0 names the caller's group when the call is made.
        if (selector == 0)
        {
            request.group = process->process_group_id();
        }
        else if (selector < -1)
        {
            request.group = static_cast<u32>(-static_cast<i64>(selector));
        }
        request.stopped = (options & 2U) != 0;
        request.continued = (options & 8U) != 0;
        request.raw_options = options;
        request.usage = static_cast<uptr>(a[3]);
        request.word_bytes = Codec::profile.word_bytes;
        return native::begin_child_wait(kernel, pid, request, complete);
    }
    if (is(Operation::getpriority) || is(Operation::setpriority))
    {
        return linux_priority(kernel, *process, is(Operation::setpriority), a[0], a[1], static_cast<i32>(a[2]));
    }
    if (is(Operation::pidfd_open))
    {
        const auto target = static_cast<i32>(a[0]);
        const u32 flags = a[1];
        if (target <= 0 || (flags & ~lu::OpenCodec<Profile>::nonblock))
        {
            return -22;
        }
        auto fd = kernel.scheduler().create_pidfd(pid, target, flags ? posix::o_NONBLOCK : 0);
        return fd ? fd.value() : -syscall::ErrnoMapper::errno_for(fd.status());
    }
    if (is(Operation::waitid))
    {
        // P_ALL, P_PID, P_PGID (0 = the caller's group) and P_PIDFD; WEXITED 4,
        // WSTOPPED 2, WCONTINUED 8, WNOHANG 1 and WNOWAIT 0x01000000. RV32
        // musl implements waitpid through this call.
        const u32 kind = static_cast<u32>(a[0]), id = static_cast<u32>(a[1]);
        const u32 options = static_cast<u32>(a[3]);
        constexpr u32 nowait = 0x01000000U;
        if (kind > 3 || (kind == 1 && (id == 0 || id > 0x7fffffffU)) || (kind == 2 && id > 0x7fffffffU)
            || (options & ~(15U | nowait)) || !(options & 14U))
        {
            return -22;
        }
        native::ChildWaitRequest request{
            kind == 0 ? -1 : static_cast<i32>(id),
            static_cast<uptr>(a[2]),
            (options & 1U) != 0,
            true,
            Codec::profile.big_endian
        };
        if (kind == 3)
        {
            auto file = kernel.posix().pin(static_cast<i32>(id));
            if (!file || !file->pid_target)
            {
                return -9;
            }
            request.pidfd = static_cast<i32>(id);
            request.selector = file->pid_target;
            request.nonblock = file->flags & posix::o_NONBLOCK;
        }
        if (kind == 2)
        {
            request.group = id ? id : process->process_group_id();
        }
        request.exited = (options & 4U) != 0;
        request.stopped = (options & 2U) != 0;
        request.continued = (options & 8U) != 0;
        request.nowait = (options & nowait) != 0;
        request.idtype = static_cast<u8>(kind);
        request.raw_options = options;
        request.usage = static_cast<uptr>(a[4]);
        request.word_bytes = Codec::profile.word_bytes;
        request.siginfo_code = static_cast<u8>(native::SignalInfoCodec<Profile>::code_offset);
        request.child_signal = static_cast<u8>(user::job::linux_numbering<Profile>.child);
        return native::begin_child_wait(kernel, pid, request, complete);
    }
    if (is(Operation::mknod) || is(Operation::mknodat))
    {
        const bool at = is(Operation::mknodat);
        const u16 mode = static_cast<u16>(a[at ? 2 : 1]);
        const auto type = mode & fs::mode_type_mask;
        if (type && type != fs::mode_fifo && type != fs::mode_regular)
        {
            return -38;
        }
        PathString path;
        if (auto status = copy_pathname(space, static_cast<uptr>(a[at ? 1 : 0]), path); !status)
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
        const auto status = kernel.posix().mknodat(at ? static_cast<i32>(a[0]) : posix::at_FDCWD, path.view(), mode);
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::openat) || is(Operation::open) || is(Operation::creat))
    {
        using Open = lu::OpenCodec<Profile>;
        const bool relative = is(Operation::openat), create = is(Operation::creat);
        // Linux declares flags/dirfd as int and mode as umode_t on every ABI.
        const u32 flags = create ? Open::create | Open::truncate | 1U : static_cast<u32>(a[relative ? 2 : 1]);
        const u16 mode = static_cast<u16>(a[relative ? 3 : create ? 1 : 2]);
        const i32 dirfd = relative ? static_cast<i32>(static_cast<u32>(a[0])) : posix::at_FDCWD;
        constexpr u32 unnamed = 020000000;
        const bool tmpfile = (flags & unnamed) && !(flags & Open::path);
        if (tmpfile && (!(flags & Open::directory) || !(flags & 3) || (flags & Open::create)))
        {
            return -22;
        }
        auto request = Open::decode(flags & ~unnamed);
        if (!request)
        {
            return -22;
        }
        PathString path;
        if (auto status = copy_pathname(space, static_cast<uptr>(a[relative ? 1 : 0]), path); !status.ok())
        {
            return -syscall::ErrnoMapper::errno_for(status);
        }
        if (tmpfile)
        {
            // No provider creates an unnamed inode. Let callers retry with a name.
            const auto dir = kernel.posix().statat(dirfd, path.view());
            if (!dir)
            {
                return -syscall::ErrnoMapper::errno_for(dir.status());
            }
            return dir.value().type == fs::NodeType::directory ? -95 : -20;
        }
        // O_NOCTTY is decoded into the native flag: the common service skips
        // the automatic controlling-terminal acquisition of a /dev/pts open.
        if constexpr (!std::is_void_v<FileCalls>)
        {
            if ((request.value().native_flags & posix::o_TRUNC) || !(request.value().native_flags & posix::o_NONBLOCK))
            {
                return FileCalls::open(
                    kernel,
                    *process,
                    dirfd,
                    path.view(),
                    request.value().native_flags,
                    mode & 07777u,
                    Open::max_regular_size(request.value()),
                    complete
                );
            }
        }
        auto opened = kernel.posix().openat_limited(
            dirfd,
            path.view(),
            request.value().native_flags,
            mode & 07777u,
            Open::max_regular_size(request.value())
        );
        return opened ? static_cast<i64>(opened.value()) : -syscall::ErrnoMapper::errno_for(opened.status());
    }
    if (is(Operation::read) || is(Operation::write) || is(Operation::readv) || is(Operation::writev))
    {
        const auto fd = static_cast<i32>(a[0]);
        const auto pinned = kernel.posix().pin(fd);
        const bool writing = is(Operation::write) || is(Operation::writev);
        if (!pinned || !(writing ? pinned->writable : pinned->readable))
        {
            return -9;
        }
        const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pinned);
        if (is(Operation::readv) || is(Operation::writev))
        {
            return shared(writing ? syscall::Number::writev : syscall::Number::readv);
        }
        return shared(writing ? syscall::Number::write : syscall::Number::read);
    }
    if (is(Operation::getrandom))
    {
        constexpr u32 nonblock = 1, random = 2, insecure = 4;
        const u32 flags = static_cast<u32>(a[2]);
        if ((flags & ~(nonblock | random | insecure)) || ((flags & random) && (flags & insecure)))
        {
            return -22;
        }
        // Both Linux pools use the same trusted source. Never synthesize entropy.
        hw::Syscall call{
            static_cast<uptr>(syscall::Number::getrandom),
            {static_cast<uptr>(a[0]), static_cast<uptr>(a[1]), flags & nonblock}
        };
        return native(call, complete);
    }
    if (is(Operation::close))
    {
        const auto status =
            *kernel.scheduler().try_close_descriptor(process->resources(), static_cast<i32>(a[0]), false, true);
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::fsync))
    {
        return shared(syscall::Number::fsync);
    }
    if (is(Operation::fdatasync))
    {
        return shared(syscall::Number::fdatasync);
    }
    if (is(Operation::exit))
    {
        return shared(syscall::Number::exit);
    }
    if (is(Operation::exit_group))
    {
        return shared(syscall::Number::exit_group);
    }
    if (is(Operation::fallocate) || is(Operation::fadvise64) || is(Operation::fadvise64_64)
        || is(Operation::arm_fadvise64_64))
    {
        constexpr bool wide = Codec::profile.word_bytes == 8;
        const auto pair = [&](usize at) -> i64
        {
            if constexpr (wide)
            {
                return static_cast<i64>(a[at]);
            }
            return Codec::profile.big_endian ? lu::SeekCodec<Profile>::wide_offset(a[at], a[at + 1])
                                             : lu::SeekCodec<Profile>::wide_offset(a[at + 1], a[at]);
        };
        const auto fd = static_cast<i32>(a[0]);
        if (is(Operation::fallocate))
        {
            auto status = kernel.posix().fallocate(fd, a[1], pair(2), pair(wide ? 3 : 4));
            return status                                     ? 0
                   : status.code() == StatusCode::unsupported ? -95
                                                              : -syscall::ErrnoMapper::errno_for(status);
        }
        // ARM and PPC place advice before aligned pairs. O32 passes it on the stack.
        const bool reordered =
            Profile == lu::Profile::arm32 || (Profile == lu::Profile::ppc && is(Operation::fadvise64_64));
        const bool short_length =
            is(Operation::fadvise64) && (Profile == lu::Profile::i386 || Profile == lu::Profile::ppc);
        const usize start = Codec::profile.aligned_64bit_pairs ? 2 : 1;
        const i64 offset = pair(start);
        const i64 length = short_length ? static_cast<u32>(a[start + 2]) : pair(start + (wide ? 1 : 2));
        u32 advice{};
        if constexpr (Profile == lu::Profile::mips)
        {
            const auto sp = static_cast<u32>(frame.sp);
            std::array<u8, 4> bytes{};
            if (sp > 0xffffffffU - 27 || !uaccess::copy_from_user(space, bytes.data(), sp + 24, 4))
            {
                return -14;
            }
            for (auto byte : bytes)
            {
                advice = (advice << 8) | byte;
            }
        }
        else
        {
            advice = a[reordered ? 1 : wide ? 3 : start + (short_length ? 3 : 4)];
        }
        auto file = kernel.posix().pin(fd);
        if (!file || (file->flags & posix::o_PATH))
        {
            return -9;
        }
        if (file->pipe != sched::invalid_description)
        {
            return -29;
        }
        if (!file->node && !file->native_shared_file)
        {
            return -22;
        }
        if (offset < 0 || length < 0 || advice > 5)
        {
            return -22;
        }
        // Hints are nonbinding. These providers have no per-open read-ahead policy.
        return 0;
    }
    if (is(Operation::madvise))
    {
        auto status = native::native_madvise(process->resources(), a[0], a[1], a[2]);
        return status ? 0 : status.code() == StatusCode::unsupported ? -95 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::mprotect))
    {
        if (a[0] % hw::page_size || (a[2] & ~u64{7}))
        {
            return -22;
        }
        if (!a[1])
        {
            return 0;
        }
        const auto protection = a[2] == posix::prot_WRITE ? posix::prot_READ | posix::prot_WRITE : a[2];
        hw::Syscall call{
            static_cast<uptr>(syscall::Number::mprotect),
            {static_cast<uptr>(a[0]), static_cast<uptr>(a[1]), static_cast<uptr>(protection)}
        };
        return native(call, complete);
    }
    if (is(Operation::munmap))
    {
        return shared(syscall::Number::munmap);
    }
    if (is(Operation::brk))
    {
        // Linux's raw syscall returns the unchanged break on failure. Libc
        // translates a failed request; errno encoding must not touch this value.
        const auto result = shared(syscall::Number::brk);
        return result < 0 ? static_cast<i64>(process->resources().vm().program_break) : result;
    }
    if (is(Operation::mmap) || is(Operation::mmap2))
    {
        const auto flags = mmap_flags<Profile>(a[3]);
        if (!flags || (!is(Operation::mmap2) && a[5] % hw::page_size))
        {
            return -22;
        }
        const bool anonymous_mapping = flags & OK_MAP_ANONYMOUS;
        u64 byte_offset = anonymous_mapping ? 0 : a[5];
        if (is(Operation::mmap2))
        {
            if (byte_offset > (~uptr{0} >> 12))
            {
                return -22;
            }
            byte_offset *= 4096;
        }
        if (byte_offset > ~uptr{0})
        {
            return -22;
        }
        hw::Syscall call{static_cast<uptr>(syscall::Number::mmap), {}};
        for (usize i = 0; i < call.arguments.size(); ++i)
        {
            call.arguments[i] = static_cast<uptr>(a[i]);
        }
        call.arguments[3] = flags;
        if (anonymous_mapping)
        {
            call.arguments[4] = ~uptr{0};
        }
        call.arguments[5] = static_cast<uptr>(byte_offset);
        return native(call, complete);
    }
    if (is(Operation::clock_settime) || is(Operation::clock_settime32) || is(Operation::clock_settime64))
    {
        if (static_cast<u32>(a[0]) != 0)
        {
            return -22;
        }
        const auto format =
            is(Operation::clock_settime64) ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;
        std::array<u8, 16> record{};
        const usize size = Codec::timespec_size(format);
        if (!uaccess::copy_from_user(space, record.data(), static_cast<uptr>(a[1]), size))
        {
            return -14;
        }
        auto value = Codec::decode_timespec({record.data(), size}, format);
        if (!value)
        {
            return -22;
        }
        const auto status = user::set_realtime_checked(
            {value.value().seconds, value.value().nanoseconds},
            process->credentials(),
            [](time::EpochTime epoch) { return arch::set_realtime_now(epoch); }
        );
        if (status)
        {
            kernel.scheduler().timerfd_clock_changed();
        }
        return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
    }
    if (is(Operation::clock_gettime) || is(Operation::clock_gettime32) || is(Operation::clock_gettime64)
        || (is(Operation::clock_getres) || is(Operation::clock_getres_time32)) || is(Operation::clock_getres_time64))
    {
        const u32 clock = static_cast<u32>(a[0]);
        if (cpu_clock(clock))
        {
            const auto sample = cpu_time(kernel.scheduler(), pid, clock);
            if (!sample)
            {
                return -22;
            }
            const bool resolution =
                is(Operation::clock_getres) || is(Operation::clock_getres_time32) || is(Operation::clock_getres_time64);
            if (resolution && !a[1])
            {
                return 0;
            }
            // PROF and VIRT report a tick, SCHED reports nanoseconds.
            const u64 ns = resolution ? ((clock >> 31) && (clock & 3) < 2 ? 10000000 : 1) : *sample;
            const auto format = is(Operation::clock_gettime64) || is(Operation::clock_getres_time64)
                                    ? lu::TimeFormat::kernel_timespec
                                    : lu::TimeFormat::legacy_timespec;
            std::array<u8, 16> bytes{};
            const auto size = Codec::timespec_size(format);
            if (!Codec::encode_timespec(
                    {bytes.data(), size},
                    format,
                    {static_cast<i64>(ns / 1000000000), static_cast<i64>(ns % 1000000000)}
                ))
            {
                return -75;
            }
            return uaccess::copy_to_user(space, static_cast<uptr>(a[1]), bytes.data(), size) ? 0 : -14;
        }
        return linux_file_io::linux_clock_record<Profile>(
            space,
            decoded.value(),
            (is(Operation::clock_getres) || is(Operation::clock_getres_time32)) || is(Operation::clock_getres_time64),
            is(Operation::clock_gettime64) || is(Operation::clock_getres_time64)
        );
    }

    if (is(Operation::prctl))
    {
        // PR_SET_NAME and PR_GET_NAME: the calling thread's comm.
        constexpr u64 set_name = 15, get_name = 16;
        auto* thread = kernel.scheduler().current_thread();
        auto* process = kernel.scheduler().find(pid);
        const auto option = static_cast<u32>(a[0]);
        if (!process || !thread || thread->owner != pid)
        {
            return -22;
        }
        if (option == 1 || option == 2)
        {
            if (option == 1)
            {
                const auto signal = static_cast<u32>(a[1]);
                if (signal > job::linux_numbering<Profile>.max)
                {
                    return -22;
                }
                thread->parent_death_signal = static_cast<u8>(signal);
                return 0;
            }
            std::array<u8, 4> bytes{};
            lu::UnixPathCodec<Profile>::store(bytes, thread->parent_death_signal);
            return uaccess::copy_to_user(space, a[1], bytes.data(), bytes.size()) ? 0 : -14;
        }
        if (option == 38 || option == 39)
        {
            const auto args = Bridge::decode_call_copying_stack(
                frame,
                5,
                [&](uptr at, std::span<u8> bytes)
                { return uaccess::copy_from_user(space, bytes.data(), at, bytes.size()); }
            );
            if (!args)
            {
                return -14;
            }
            const auto& words = args.value().arguments;
            if (words[1] != (option == 38 ? 1u : 0u) || words[2] || words[3] || words[4])
            {
                return -22;
            }
            if (option == 39)
            {
                return thread->no_new_privs;
            }
            thread->no_new_privs = true;
            return 0;
        }
        if (option == 40)
        {
            using Message = lu::UnixMessageCodec<Profile>;
            std::array<u8, Message::word_bytes> bytes{};
            Message::store(bytes, thread->tls.clear_tid_address);
            return uaccess::copy_to_user(space, a[1], bytes.data(), bytes.size()) ? 0 : -14;
        }
        if (option != set_name && option != get_name)
        {
            return -22;
        }
        std::array<char, sched::max_command_name> name{};
        if (option == get_name)
        {
            const auto shown = process->thread_name(*thread);
            for (usize i = 0; i < shown.size(); ++i)
            {
                name[i] = shown[i];
            }
            return uaccess::copy_to_user(space, static_cast<uptr>(a[1]), name.data(), name.size()) ? 0 : -14;
        }
        usize size = 0;
        for (; size < name.size() - 1; ++size)
        {
            // Byte by byte: the string may end just below an unmapped page.
            if (!uaccess::copy_from_user(space, &name[size], static_cast<uptr>(a[1]) + size, 1))
            {
                return -14;
            }
            if (!name[size])
            {
                break;
            }
        }
        kernel.scheduler().name_thread(*process, *thread, {name.data(), size});
        return 0;
    }
    if (is(Operation::set_tid_address))
    {
        // Linux records the caller's pointer without accessing its mapping.
        auto* thread = kernel.scheduler().current_thread();
        if (!thread || thread->owner != pid || thread->state != sched::ProcessState::running)
        {
            return -22;
        }
        if (thread->tid > 0x7fffffffU)
        {
            return -75;
        }
        thread->tls.clear_tid_address = static_cast<uptr>(a[0]);
        return static_cast<i64>(thread->tid);
    }
    uptr pointer = static_cast<uptr>(a[0]);
    if constexpr (Profile == lu::Profile::x86_64)
    {
        if (is(Operation::set_thread_area))
        {
            return -38;
        }
    }
    if (is(Operation::arch_prctl))
    {
        if (a[0] != 0x1002)
        {
            return -22;
        }
        pointer = static_cast<uptr>(a[1]);
    }
    if constexpr (Profile == lu::Profile::i386)
    {
        if (!is(Operation::set_thread_area))
        {
            return -38;
        }
        std::array<u32, 4> descriptor{};
        if (!uaccess::copy_from_user(space, descriptor.data(), pointer, sizeof(descriptor))
            || !uaccess::user_range(space, pointer, sizeof(descriptor), true))
        {
            return -14;
        }
        if ((descriptor[0] != ~u32{0} && descriptor[0] != Bridge::i386_tls_entry) || descriptor[2] != 0xfffff
            || descriptor[3] != 0x51)
        {
            return -22;
        }
        const auto base = descriptor[1];
        if (base != 0 && (base < hw::user_begin || base >= hw::user_end))
        {
            return -22;
        }
        descriptor[0] = Bridge::i386_tls_entry;
        if (!uaccess::copy_to_user(space, pointer, descriptor.data(), sizeof(descriptor)))
        {
            return -14;
        }
        pointer = base;
    }
    // Native n64 transports the entire Linux unsigned-long TLS value. The
    // emulated RDHWR returns this word; neither this call nor entry dereferences it.
    if constexpr (Profile != lu::Profile::mips64)
    {
        if (pointer != 0 && (pointer < hw::user_begin || pointer >= hw::user_end))
        {
            return -22;
        }
    }
    return Bridge::set_thread_pointer(frame, {pointer}, Bridge::thread_pointer_route) ? 0 : -22;
}

// Only errors produced by this bounded adapter/shared open/read-write/anonymous-VM
// path are covered. Other Linux operations require their own complete errno map.
template <lu::Profile Profile>
Status complete(hw::UserFrame& frame, i64 result)
{
    using Codec = lu::Codec<Profile>;
    using Bridge = lu::NativeBridge<Profile>;
    using Operation = lu::Operation;
    // Terminal opens return ENXIO and ENOSPC unchanged: both are one number on
    // every profile, MIPS included.
    static_assert(*Codec::errno_number(lu::Error::e_nxio) == 6 && *Codec::errno_number(lu::Error::e_nospc) == 28);
    if constexpr (Codec::profile.word_bytes == 4 && Codec::profile.error_convention == lu::ErrorConvention::negative)
    {
        // Scalar IDs are unsigned values with no Linux errno interpretation.
        // Preserve valid high uid32/gid32 values without weakening the generic
        // syscall return codec's reserved-negative-error-range contract.
        const auto number = Bridge::syscall_number(frame);
        auto identity = [&](Operation legacy, Operation wide)
        {
            const auto selected =
                Codec::syscall_number(wide).has_value() ? Codec::syscall_number(wide) : Codec::syscall_number(legacy);
            return selected && number == *selected;
        };
        if (result >= 0 && static_cast<u64>(result) <= 0xffffffffULL
            && (identity(Operation::getuid, Operation::getuid32) || identity(Operation::geteuid, Operation::geteuid32)
                || identity(Operation::getgid, Operation::getgid32)
                || identity(Operation::getegid, Operation::getegid32)))
        {
            constexpr usize slot = Profile == lu::Profile::i386 ? 7 : Codec::profile.return_register;
            frame.registers[slot] = static_cast<uptr>(result);
            return Status::success();
        }
    }
    if (result < -4095)
    {
        return Status::invalid_argument("Linux bootstrap result is outside the errno range");
    }
    u32 error = result < 0 ? static_cast<u32>(-result) : 0;
    if constexpr (Profile == lu::Profile::mips || Profile == lu::Profile::mips64)
    {
        if (error == 35)
        {
            error = 45;
        }
        else if (error == 37)
        {
            error = 46;
        }
    }
    if (error == 42)
    {
        error = *Codec::errno_number(lu::Error::e_nomsg);
    }
    else if (error == 43)
    {
        error = *Codec::errno_number(lu::Error::e_idrm);
    }
    else if (error == 3)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_srch);
    }
    else if (error == 38)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_nosys);
    }
    else if (error == 75)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_overflow);
    }
    else if (error == 30)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_rofs);
    }
    else if (error == 110)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_timedout);
    }
    else if (error == 95)
    {
        error = *lu::Codec<Profile>::errno_number(lu::Error::e_opnotsupp);
    }
    // Interface ioctls (ok/user/linux_interface_ioctl.hpp).
    else if (error == 99)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_addrnotavail);
    }
    else if (error == 100)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_netdown);
    }
    else if (error == 101)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_netunreach);
    }
    else if (error == 89)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_destaddrreq);
    }
    else if (error == 105)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_nobufs);
    }
    else if (error == 90)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_msgsize);
    }
    else if (error == 91 && (Profile == lu::Profile::mips || Profile == lu::Profile::mips64))
    {
        error = 98;
    }
    else if (error == 92)
    {
        error = lu::tcp_errno_enoprotoopt[static_cast<usize>(Profile)];
    }
    else if (error == 111)
    {
        error = lu::tcp_errno_econnrefused[static_cast<usize>(Profile)];
    }
    else if (error == 104)
    {
        error = lu::tcp_errno_econnreset[static_cast<usize>(Profile)];
    }
    else if (error == 103)
    {
        error = lu::tcp_errno_econnaborted[static_cast<usize>(Profile)];
    }
    else if (error == 113)
    {
        error = lu::tcp_errno_ehostunreach[static_cast<usize>(Profile)];
    }
    else if (error == 114)
    {
        error = lu::tcp_errno_ealready[static_cast<usize>(Profile)];
    }
    else if (error == 115)
    {
        error = lu::tcp_errno_einprogress[static_cast<usize>(Profile)];
    }
    else if (error == 71)
    {
        error = lu::tcp_errno_eproto[static_cast<usize>(Profile)];
    }
    else if (error == 106)
    {
        error = lu::tcp_errno_eisconn[static_cast<usize>(Profile)];
    }
    else if (error == 107)
    {
        error = lu::tcp_errno_enotconn[static_cast<usize>(Profile)];
    }
    else if (error == 88)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_notsock);
    }
    else if (error == 98)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_addrinuse);
    }
    else if (error == 97)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_afnosupport);
    }
    else if (error == 93)
    {
        error = *lu::UdpConstants<Profile>::errno_number(lu::UdpErrno::e_protonosupport);
    }
    error = lu::OpenCodec<Profile>::pathname_errno(error);
    return lu::NativeBridge<Profile>::encode_return(frame, {error ? 0 : static_cast<u64>(result), error});
}
} // namespace ok::user::linux_bootstrap

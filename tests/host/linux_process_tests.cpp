#include "../../src/fs/inotify.hpp"
#include "../../src/smp/cpu_time.hpp"
#include "unavailable_realtime.hpp"
// Actual Linux adapter/common native copy boundary with hosted mappings only.
#include "native_runtime_units.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/fs/procfs.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <tuple>
using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
namespace lu = ok::abi::linux_user;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace mock
{
alignas(16) std::array<std::byte, 8192> memory{};
uptr forbidden{};
usize copies{};
u64 entry_clock{1};
u64 uptime = 3000000042;
u64 delay{};
} // namespace mock

namespace ok::arch
{
Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    const auto now = mock::uptime;
    mock::uptime += mock::delay;
    mock::delay = 0;
    return now;
}

u64 clock_resolution_ns()
{
    return 1;
}
} // namespace ok::arch

namespace ok::arch::execution
{
bool supported() noexcept
{
    return false;
}

OwnershipReport ownership_report() noexcept
{
    return {};
}

Status release_idle_tables() noexcept
{
    return {};
}

Status initialize()
{
    return Status::unsupported();
}

Result<AddressSpace> create_space(MappingView)
{
    return Status::unsupported();
}

Status update_space(const AddressSpace&, MappingView, MappingView)
{
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
    space = {};
    return Status::success();
}

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& view)
{
    if (!view.valid())
    {
        mock::entry_clock += 50000;
        return Status::invalid_argument("hosted entry requires a live lease");
    }
    auto result = enter(space, frame);
    if (result)
    {
        result.value().kernel_stack_pointer = view.lower(); // Synthetic hosted capture only.
    }
    return result;
}

Result<Trap> enter(AddressSpace&, UserFrame&)
{
    return Status::unsupported();
}

UserFrame initial_frame(uptr pc, uptr sp)
{
    UserFrame f{};
    f.pc = pc;
    f.sp = sp;
    return f;
}

Syscall syscall(const UserFrame&)
{
    return {};
}

void set_return_value(UserFrame& f, i64 v)
{
    f.registers[0] = static_cast<uptr>(v);
}

bool user_range(const AddressSpace&, uptr address, usize size, bool)
{
    return !size
           || (address >= user_begin && address - user_begin < mock::memory.size()
               && size <= mock::memory.size() - (address - user_begin)
               && (!mock::forbidden || address >= mock::forbidden + 1 || size <= mock::forbidden - address));
}

Status copy_from_user(const AddressSpace& s, void* out, uptr address, usize size)
{
    ++mock::copies;
    if (!user_range(s, address, size, false))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(out, mock::memory.data() + address - user_begin, size);
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& s, uptr address, const void* in, usize size)
{
    if (!user_range(s, address, size, true))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(mock::memory.data() + address - user_begin, in, size);
    }
    return Status::success();
}

Result<u32*> user_word(const AddressSpace& s, uptr address, bool write)
{
    if (address % sizeof(u32))
    {
        return Status::invalid_argument();
    }
    if (!user_range(s, address, sizeof(u32), write))
    {
        return Status::fault();
    }
    return reinterpret_cast<u32*>(mock::memory.data() + (address - user_begin));
}
} // namespace ok::arch::execution

template <lu::Profile P>
void profile(Kernel& kernel, sched::ProcessId pid, usize number_slot, std::array<usize, 4> slots)
{
    auto call = [&](lu::Operation operation, std::array<uptr, 4> args, i64 forced = 0, bool forward = false)
    {
        auto number = lu::Codec<P>::syscall_number(operation);
        CHECK(number);
        hw::UserFrame frame{};
        frame.registers[number_slot] = *number;
        for (usize i = 0; i < args.size(); ++i)
        {
            frame.registers[slots[i]] = args[i];
        }
        bool complete = true;
        usize callbacks = 0;
        hw::Syscall received{};
        auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            complete,
            [&](hw::Syscall request, bool& done)
            {
                ++callbacks;
                received = request;
                if (operation == lu::Operation::clone && (args[0] & 0x4000))
                {
                    CHECK(user::linux_bootstrap::take_vfork_request() == ((args[0] & 0x100) != 0));
                }
                return forward ? native::dispatch(kernel, pid, request, done) : forced;
            }
        );
        CHECK(complete);
        CHECK(user::linux_bootstrap::complete<P>(frame, result));
        auto returned = lu::NativeBridge<P>::decode_return(frame);
        CHECK(returned);
        if (result >= 0)
        {
            CHECK(returned.value().error == 0 && returned.value().value == static_cast<u64>(result));
        }
        else
        {
            CHECK(
                returned.value().error
                == static_cast<u32>(
                    (P == lu::Profile::mips || P == lu::Profile::mips64) && result == -75   ? 79
                    : (P == lu::Profile::mips || P == lu::Profile::mips64) && result == -38 ? 89
                                                                                            : -result
                )
            );
        }
        return std::tuple{i64(result), callbacks, received};
    };
    CHECK(std::get<0>(call(lu::Operation::getpid, {}, 0, true)) == static_cast<i64>(pid));
    CHECK(std::get<0>(call(lu::Operation::getppid, {}, 0, true)) == 0);
    CHECK(std::get<0>(call(lu::Operation::gettid, {}, 0, true)) == static_cast<i64>(pid));
    CHECK(
        std::get<0>(call(lu::Operation::set_tid_address, {hw::user_begin, 0, 0, 0}, 0, true)) == static_cast<i64>(pid)
    );
    CHECK(kernel.scheduler().find(pid)->leader().tls.clear_tid_address == hw::user_begin);
    CHECK(kernel.posix().gettid() == pid); // One task-ID domain; a leader TID equals TGID.
    bool native_done = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_GETTID, {}}, native_done) == static_cast<i64>(kernel.posix().gettid()));
    const auto leader = kernel.scheduler().find(pid)->leader().tid;
    static u64 cpu_clock;
    cpu_clock = 1;
    kernel.scheduler().set_accounting_clock([]() noexcept { return cpu_clock; });
    auto peer = kernel.scheduler().create_thread(pid, kernel.scheduler().find(pid)->leader().context);
    CHECK(peer && peer.value() != pid && kernel.scheduler().activate_thread(pid, peer.value()));
    CHECK(std::get<0>(call(lu::Operation::getpriority, {0, 0})) == 20);
    CHECK(std::get<0>(call(lu::Operation::setpriority, {0, 0, 7})) == 0);
    CHECK(std::get<0>(call(lu::Operation::getpriority, {0, peer.value()})) == 13);
    CHECK(std::get<0>(call(lu::Operation::getpriority, {2, 0})) == 20);
    CHECK(std::get<0>(call(lu::Operation::setpriority, {0, 0, 0})) == -13);
    CHECK(sched::nice_runtime(1000, 7) > 1000 && sched::nice_runtime(1000, -7) < 1000);
    kernel.scheduler().account_user_mode(sched::SchedulerState::UserEntry::begin);
    cpu_clock += 1200003000;
    kernel.scheduler().account_user_mode(sched::SchedulerState::UserEntry::trapped);
    cpu_clock += 35000000;
    using Usage = lu::UsageCodec<P>;
    constexpr usize width = lu::Codec<P>::profile.word_bytes;
    auto raw = [&](u32 number, uptr arg, uptr pointer)
    {
        hw::UserFrame frame{};
        frame.registers[number_slot] = number;
        frame.registers[slots[0]] = arg;
        frame.registers[slots[1]] = pointer;
        bool done = true;
        return user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            done,
            [](hw::Syscall, bool&) -> i64 { return -38; }
        );
    };
    const auto read_word = [&](usize index)
    {
        return lu::UnixPathCodec<P>::load(
            {reinterpret_cast<const u8*>(mock::memory.data() + 512 + width * index), width}
        );
    };
    constexpr auto usage_at = hw::user_begin + 512;
    CHECK(raw(Usage::getrusage, 1, usage_at) == 0);
    CHECK(read_word(0) == 1 && read_word(1) == 200003 && !read_word(2) && read_word(3) == 35000);
    CHECK(raw(Usage::getrusage, 2, usage_at) == -22);
    CHECK(raw(Usage::getrusage, 0, 0) == -14);
    CHECK(raw(Usage::times, usage_at, 0) == 300 && read_word(0) >= 120 && read_word(1) >= 3);
    CHECK(raw(Usage::times, 0, 0) == 300);
    const auto op = lu::Codec<P>::syscall_number(lu::Operation::clock_gettime64) ? lu::Operation::clock_gettime64
                                                                                 : lu::Operation::clock_gettime;
    CHECK(std::get<0>(call(op, {3, usage_at})) == 0);
    constexpr auto format = lu::Codec<P>::syscall_number(lu::Operation::clock_gettime64)
                                ? lu::TimeFormat::kernel_timespec
                                : lu::TimeFormat::legacy_timespec;
    auto time = lu::Codec<P>::decode_timespec(
        {reinterpret_cast<const u8*>(mock::memory.data() + 512), lu::Codec<P>::timespec_size(format)},
        format
    );
    CHECK(time && time.value().seconds == 1 && time.value().nanoseconds == 235003000);
    const auto copied = mock::copies;
    CHECK(std::get<0>(call(lu::Operation::getpid, {}, 0, true)) == static_cast<i64>(pid));
    CHECK(std::get<0>(call(lu::Operation::gettid, {}, 0, true)) == static_cast<i64>(peer.value()));
    CHECK(std::get<0>(call(lu::Operation::set_tid_address, {1, 0, 0, 0}, 0, true)) == static_cast<i64>(peer.value()));
    CHECK(mock::copies == copied);
    CHECK(kernel.scheduler().find_thread(pid, peer.value())->tls.clear_tid_address == 1);
    CHECK(kernel.scheduler().find_thread(pid, leader)->tls.clear_tid_address == hw::user_begin);
    CHECK(kernel.scheduler().exit_thread(pid, peer.value()).value() == 1);
    CHECK(kernel.scheduler().activate_thread(pid, leader));
    CHECK(raw(Usage::getrusage, 1, usage_at) == 0 && read_word(0) == 0);
    CHECK(raw(Usage::getrusage, 0, usage_at) == 0 && read_word(0) >= 1);
    CHECK(std::get<0>(call(op, {2, usage_at})) == 0);
    const auto identity = [&](lu::Operation legacy, lu::Operation wide, uptr expected)
    {
        const auto selected = lu::Codec<P>::syscall_number(wide) ? wide : legacy;
        CHECK(std::get<0>(call(selected, {}, 0, true)) == static_cast<i64>(expected));
        if (lu::Codec<P>::syscall_number(wide))
        {
            CHECK(std::get<0>(call(legacy, {}, 0, true)) == static_cast<i64>(expected > 65535 ? 65534 : expected));
        }
    };
    identity(lu::Operation::getuid, lu::Operation::getuid32, 0x12345678);
    identity(lu::Operation::geteuid, lu::Operation::geteuid32, 0x12345678);
    identity(lu::Operation::getgid, lu::Operation::getgid32, 0x76543210);
    identity(lu::Operation::getegid, lu::Operation::getegid32, 0x76543210);
    if (lu::Codec<P>::syscall_number(lu::Operation::fork))
    {
        auto [result, callbacks, request] = call(lu::Operation::fork, {}, -11);
        CHECK(result == -11 && callbacks == 1 && request.number == OK_SYS_FORK);
        CHECK(std::get<0>(call(lu::Operation::fork, {}, -75)) == -75);
    }
    constexpr uptr sigchld = P == lu::Profile::mips || P == lu::Profile::mips64 ? 18 : 17;
    auto [result, callbacks, request] = call(lu::Operation::clone, {sigchld, 0, 0, 0}, -11);
    CHECK(result == -11 && callbacks == 1 && request.number == OK_SYS_FORK);
    CHECK(std::get<0>(call(lu::Operation::clone, {sigchld | 0x4100, hw::user_begin, 0, 0}, -11)) == -11);
    CHECK(std::get<0>(call(lu::Operation::clone, {sigchld | 0x4000, hw::user_begin, 0, 0}, -11)) == -11);
    auto rejected = call(lu::Operation::clone, {sigchld | 0x100, 0, 0, 0});
    CHECK(std::get<0>(rejected) == -38 && std::get<1>(rejected) == 0);
    auto stacked = call(lu::Operation::clone, {sigchld, hw::user_begin, 0, 0}, -11);
    CHECK(std::get<0>(stacked) == -11 && std::get<1>(stacked) == 1);
    {
        // A vfork-style clone's stack reaches the fork before the child is
        // published (the native runtime's fork takes it and writes the SP
        // itself, so a CPU that picks the child at once never runs it on the
        // parent's stack); a fork that leaves it gets the SP written after
        // the fact, and the per-CPU slot never outlives the call.
        namespace lb = user::linux_bootstrap;
        constexpr uptr stack = hw::user_begin + 0x3000, sentinel = hw::user_begin + 0x5550;
        auto child = kernel.posix().fork(pid);
        CHECK(child);
        auto* thread = kernel.scheduler().find_thread(child.value(), child.value());
        CHECK(thread);
        uptr seen = 0;
        CHECK(
            lb::linux_vfork<P>(
                kernel,
                pid,
                stack,
                [&]() -> i64
                {
                    CHECK(lb::take_vfork_request());
                    seen = lb::take_vfork_stack();
                    lu::NativeBridge<P>::set_stack_pointer(thread->native_frame, sentinel);
                    return static_cast<i64>(child.value());
                }
            )
            == static_cast<i64>(child.value())
        );
        CHECK(seen == stack && thread->native_frame.sp == sentinel);
        CHECK(lb::take_vfork_stack() == 0 && !lb::take_vfork_request());
        CHECK(
            lb::linux_vfork<P>(kernel, pid, stack, [&]() -> i64 { return static_cast<i64>(child.value()); })
            == static_cast<i64>(child.value())
        );
        CHECK(thread->native_frame.sp == stack);
        CHECK(lb::take_vfork_stack() == 0 && !lb::take_vfork_request());
        CHECK(lb::linux_vfork<P>(kernel, pid, stack, [] { return i64{-11}; }) == -11 && lb::take_vfork_stack() == 0);
        CHECK(kernel.posix().exit(child.value(), 0));
        CHECK(kernel.posix().wait(pid, child.value()));
    }
    constexpr uptr bad_fd = static_cast<uptr>(-1);
    using O = lu::Operation;
    if (lu::Codec<P>::syscall_number(O::fstatfs))
    {
        CHECK(std::get<0>(call(O::fstatfs, {bad_fd, 0})) == -9);
    }
    if (lu::Codec<P>::syscall_number(O::fstatfs64))
    {
        constexpr uptr size = P == lu::Profile::i386 ? 84 : P == lu::Profile::mips ? 96 : 88;
        CHECK(std::get<0>(call(O::fstatfs64, {bad_fd, size, 0})) == -9);
    }
    CHECK(std::get<0>(call(lu::Codec<P>::syscall_number(O::fcntl) ? O::fcntl : O::fcntl64, {bad_fd, 1})) == -9);
    CHECK(std::get<0>(call(lu::Operation::pidfd_open, {0, 0})) == -22);
    auto pfd = std::get<0>(call(lu::Operation::pidfd_open, {pid, 0}));
    CHECK(pfd >= 0 && kernel.posix().pin(pfd)->pid_target == pid);
    CHECK(kernel.posix().close(pfd));
    CHECK(std::get<0>(call(lu::Operation::sethostname, {hw::user_begin, 6})) == -1);
    const auto saved = kernel.posix().user_credentials();
    CHECK(kernel.posix().set_identity(0, 0));
    std::memset(mock::memory.data(), 'h', 64);
    CHECK(std::get<0>(call(lu::Operation::sethostname, {hw::user_begin, 65})) == -22);
    CHECK(std::get<0>(call(lu::Operation::sethostname, {hw::user_begin, 64})) == 0);
    CHECK(std::get<0>(call(lu::Operation::uname, {hw::user_begin + 512})) == 0);
    CHECK(
        !std::memcmp(mock::memory.data(), mock::memory.data() + 512 + 65, 64) && mock::memory[512 + 129] == std::byte{}
    );
    CHECK(kernel.posix().set_credentials(saved));
    auto exec = call(lu::Operation::execve, {hw::user_begin, hw::user_begin + 8, hw::user_begin + 16, 0}, -14);
    CHECK(std::get<0>(exec) == -14 && std::get<1>(exec) == 1 && std::get<2>(exec).number == OK_SYS_EXECVE);
    if (lu::Codec<P>::syscall_number(lu::Operation::wait4))
    {
        const auto before = kernel.scheduler().cpu_usage(*kernel.scheduler().find(pid), -1);
        const auto measured = kernel.posix().fork(pid);
        CHECK(measured && kernel.posix().activate(measured.value()));
        kernel.scheduler().account_user_mode(sched::SchedulerState::UserEntry::begin);
        cpu_clock += 2000004000;
        kernel.scheduler().account_user_mode(sched::SchedulerState::UserEntry::trapped);
        cpu_clock += 25000000;
        CHECK(kernel.posix().activate(pid));
        CHECK(kernel.posix().exit(measured.value(), 12));
        CHECK(
            std::get<0>(call(lu::Operation::wait4, {measured.value(), 0, 0, usage_at}))
            == static_cast<i64>(measured.value())
        );
        CHECK(read_word(0) == 2 && read_word(1) == 4 && read_word(3) == 25000);
        CHECK(raw(Usage::getrusage, 0xffffffffu, usage_at) == 0 && read_word(0) == before.user / 1000000000 + 2);
        auto wait = call(lu::Operation::wait4, {static_cast<uptr>(-1), hw::user_begin, 1, 0}, -10);
        CHECK(std::get<0>(wait) == -10 && std::get<1>(wait) == 0);
        if constexpr (lu::Codec<P>::profile.word_bytes == 8)
        {
            const uptr high = uptr{1} << 32;
            auto child = kernel.posix().fork(pid);
            CHECK(child && kernel.posix().exit(child.value(), 19));
            wait = call(lu::Operation::wait4, {high | child.value(), hw::user_begin + 128, high, 0}, 0, true);
            CHECK(std::get<0>(wait) == static_cast<i64>(child.value()));
            CHECK(std::get<1>(wait) == 0);
            const auto offset = hw::user_begin + 128 - hw::user_begin;
            CHECK(mock::memory[offset + (lu::Codec<P>::profile.big_endian ? 2 : 1)] == std::byte{19});
            CHECK(!kernel.scheduler().find(child.value()));
            wait = call(lu::Operation::wait4, {high | 0xffffffffU, hw::user_begin, high | 1U, 0}, -10);
            CHECK(std::get<0>(wait) == -10 && std::get<1>(wait) == 0);
        }
        // WUNTRACED 2 and WCONTINUED 8; any other option and INT_MIN fail first.
        constexpr uptr status_at = hw::user_begin + 192;
        const auto status = [&]
        {
            u32 value = 0;
            for (usize i = 0; i < 4; ++i)
            {
                value |= std::to_integer<u32>(mock::memory[status_at - hw::user_begin + i])
                         << (8 * (lu::Codec<P>::profile.big_endian ? 3 - i : i));
            }
            return value;
        };
        CHECK(std::get<0>(call(lu::Operation::wait4, {static_cast<uptr>(-1), status_at, 4, 0})) == -22);
        CHECK(std::get<0>(call(lu::Operation::wait4, {static_cast<uptr>(-1), status_at, 0x10, 0})) == -22);
        CHECK(std::get<0>(call(lu::Operation::wait4, {0x80000000U, status_at, 1, 0})) == -3);
        constexpr u32 stop = user::job::linux_numbering<P>.stop;
        auto stopped = kernel.posix().fork(pid);
        CHECK(stopped);
        CHECK(kernel.scheduler().stop_process(stopped.value(), stop));
        // Without WUNTRACED a stopped child is not reported.
        CHECK(std::get<0>(call(lu::Operation::wait4, {stopped.value(), status_at, 1, 0})) == 0);
        CHECK(
            std::get<0>(call(lu::Operation::wait4, {stopped.value(), status_at, 3, 0}))
            == static_cast<i64>(stopped.value())
        );
        CHECK(status() == ((stop << 8) | 0x7fU));
        CHECK(std::get<0>(call(lu::Operation::wait4, {stopped.value(), status_at, 3, 0})) == 0);
        CHECK(kernel.scheduler().continue_process(stopped.value()));
        // Selector 0 is the caller's group; the report is consumed once.
        CHECK(std::get<0>(call(lu::Operation::wait4, {0, status_at, 9, 0})) == static_cast<i64>(stopped.value()));
        CHECK(status() == 0xffffU);
        CHECK(std::get<0>(call(lu::Operation::wait4, {0, status_at, 9, 0})) == 0);
        const auto group = kernel.scheduler().find(pid)->process_group_id();
        CHECK(kernel.posix().exit(stopped.value(), 5));
        CHECK(
            std::get<0>(
                call(lu::Operation::wait4, {static_cast<uptr>(-static_cast<i64>(group + 1000)), status_at, 1, 0})
            )
            == -10
        );
        CHECK(
            std::get<0>(call(lu::Operation::wait4, {static_cast<uptr>(-static_cast<i64>(group)), status_at, 0, 0}))
            == static_cast<i64>(stopped.value())
        );
        CHECK(status() == (5U << 8) && !kernel.scheduler().find(stopped.value()));
    }
    std::printf(
        "PASS hosted Linux process %s: identity/TID, selected clone/fork routing, EAGAIN vs EOVERFLOW, exec forwarding "
        "and typed wait completion\n",
        lu::Codec<P>::profile.name
    );
}

void waitid_rv32(Kernel& kernel, sched::ProcessId pid, sched::ProcessId adopted)
{
    constexpr uptr output = hw::user_begin + 256;
    usize callbacks = 0;
    auto call = [&](u32 kind, u32 id, uptr address, u32 options, uptr usage, bool& done)
    {
        hw::UserFrame frame{};
        frame.registers[17] = *lu::Codec<lu::Profile::rv32>::syscall_number(lu::Operation::waitid);
        frame.registers[10] = kind;
        frame.registers[11] = id;
        frame.registers[12] = address;
        frame.registers[13] = options;
        frame.registers[14] = usage;
        done = true;
        callbacks = 0;
        return user::linux_bootstrap::dispatch<lu::Profile::rv32>(
            kernel,
            pid,
            frame,
            done,
            [&](hw::Syscall request, bool& complete)
            {
                ++callbacks;
                return native::dispatch(kernel, pid, request, complete);
            }
        );
    };
    auto field = [&](usize offset)
    {
        const auto* bytes = mock::memory.data() + output - hw::user_begin + offset;
        u32 value = 0;
        for (usize i = 0; i < 4; ++i)
        {
            value |= std::to_integer<u32>(bytes[i]) << (8 * i);
        }
        return value;
    };
    bool done = true;
    const auto* before_reap = kernel.scheduler().find(pid);
    const auto adopted_uid = kernel.scheduler().find(adopted)->credentials().uid;
    auto fd = kernel.scheduler().create_pidfd(pid, adopted, posix::o_NONBLOCK);
    CHECK(fd);
    const auto poll = [&]
    {
        auto pin = kernel.posix().pin(fd.value());
        return native::retained_description_readiness<posix::ReadinessPolicy::linux>(
                   kernel,
                   pid,
                   pin.id(),
                   posix::ReadyEvents::readable
        )
            .value()
            .events;
    };
    CHECK(poll() == posix::ReadyEvents::none);
    CHECK(call(3, fd.value(), output, 4, 0, done) == -11 && done);
    CHECK(kernel.posix().exit(adopted, 27));
    CHECK(poll() == posix::ReadyEvents::readable);
    CHECK(call(3, fd.value(), output, 4, 0, done) == 0 && done);
    CHECK(poll() == (posix::ReadyEvents::readable | posix::ReadyEvents::hangup));
    CHECK(kernel.posix().close(fd.value()));
    CHECK(call(3, fd.value(), output, 4, 0, done) == -9);
    // Reaping the adopted child frees its slot in place: the caller's PCB stays.
    CHECK(kernel.scheduler().find(pid) == before_reap);
    CHECK(field(12) == adopted && field(16) == adopted_uid && field(20) == 27);
    CHECK(!kernel.scheduler().find(adopted));
    auto child = kernel.posix().fork(pid);
    CHECK(child);
    auto* child_process = kernel.scheduler().find(child.value());
    const u32 uid = child_process->credentials().uid;
    mock::memory.fill(std::byte{0x55});
    CHECK(call(1, child.value(), output, 5, 0, done) == 0 && done && callbacks == 0);
    for (usize i = 0; i < 128; ++i)
    {
        CHECK(mock::memory[output - hw::user_begin + i] == std::byte{});
    }
    CHECK(call(1, child.value(), hw::user_begin + mock::memory.size() - 127, 4, 0, done) == -14 && callbacks == 0);
    CHECK(kernel.scheduler().find(child.value()));
    // P_PGID names a group: no child is in group <child pid>.
    CHECK(call(2, child.value(), output, 5, 0, done) == -10 && callbacks == 0);
    CHECK(call(3, 0, output, 5, 0, done) == -9 && call(2, 0x80000000U, output, 5, 0, done) == -22);
    CHECK(call(1, child.value(), output, 0x1000000, 0, done) == -22 && callbacks == 0);
    CHECK(call(1, child.value(), output, 0x14, 0, done) == -22 && callbacks == 0);
    CHECK(call(1, child.value(), output, 0x1000005, 0, done) == 0 && done && callbacks == 0);
    CHECK(call(1, child.value(), output, 5, output + 128, done) == 0 && callbacks == 0);
    CHECK(call(1, child.value(), output, 4, 0, done) == -11 && !done && callbacks == 0);
    CHECK(kernel.posix().exit(child.value(), 42));
    CHECK(kernel.posix().activate(pid));
    CHECK(call(1, child.value(), output, 4, 0, done) == 0 && done);
    CHECK(
        field(0) == 17 && field(4) == 0 && field(8) == 1 && field(12) == child.value() && field(16) == uid
        && field(20) == 42
    );
    for (usize i = 24; i < 128; ++i)
    {
        CHECK(mock::memory[output - hw::user_begin + i] == std::byte{});
    }
    CHECK(!kernel.scheduler().find(child.value()));
    CHECK(call(1, child.value(), output, 4, 0, done) == -10 && done);
    child = kernel.posix().fork(pid);
    CHECK(child);
    CHECK(kernel.scheduler().terminate_process(child.value(), 11));
    CHECK(call(0, 0, output, 4, 0, done) == 0 && done);
    CHECK(field(8) == 2 && field(12) == child.value() && field(20) == 11);
    child = kernel.posix().fork(pid);
    CHECK(child);
    // WSTOPPED and WCONTINUED reports, through P_PGID 0 (the caller's group).
    CHECK(kernel.scheduler().stop_process(child.value(), 19));
    CHECK(call(2, 0, output, 3, 0, done) == 0 && done);
    CHECK(field(8) == 5 && field(12) == child.value() && field(20) == 19);
    CHECK(call(2, 0, output, 0x1000003, 0, done) == 0 && field(12) == 0);
    CHECK(kernel.scheduler().continue_process(child.value()));
    CHECK(call(0, 0, output, 0x1000009, 0, done) == 0 && field(8) == 6 && field(20) == 18);
    CHECK(call(0, 0, output, 9, 0, done) == 0 && field(8) == 6);
    CHECK(call(0, 0, output, 9, 0, done) == 0 && field(12) == 0);
    CHECK(kernel.posix().exit(child.value(), 0));
    // WNOWAIT reports an exit without reaping it.
    CHECK(
        call(1, child.value(), output, 0x1000004, 0, done) == 0 && field(8) == 1
        && kernel.scheduler().find(child.value())
    );
    CHECK(call(1, child.value(), output, 4, 0, done) == 0 && field(8) == 1 && !kernel.scheduler().find(child.value()));
    std::puts(
        "PASS hosted RV32 waitid: full siginfo, nohang zeroing, copy admission before reap, parent compaction, "
        "block/retry, exited/signalled status"
    );
}

void procfs_idle(Kernel& kernel)
{
    kernel_procfs.attach(kernel_proc_source(kernel));
    static fs::DeviceFileSystem dev;
    CHECK(kernel.vfs().create("/proc", fs::NodeType::directory));
    CHECK(kernel.vfs().mount("/proc", kernel_procfs.root()));
    CHECK(kernel.vfs().mount("/dev", dev.root()));
    auto& service = kernel.posix();
    auto file = service.open("/dev/null", posix::o_RDONLY);
    CHECK(file);
    const auto name = std::to_string(file.value());
    std::array<std::byte, 256> link{};
    for (const auto& path :
         {"/proc/self/fd/" + name, "/proc/" + std::to_string(service.getpid()) + "/fd/" + name, "/dev/fd/" + name})
    {
        const auto read = service.readlinkat(posix::at_FDCWD, path, link);
        CHECK(read && std::string_view(reinterpret_cast<const char*>(link.data()), read.value()) == "/dev/null");
    }
    auto dir = service.open("/dev/fd", posix::o_DIRECTORY);
    CHECK(dir);
    bool listed = false;
    CHECK(
        service.enumerate_directory<posix::DirectoryPolicy::linux>(
            dir.value(),
            [&](const fs::DirectoryEntry& entry, u64) -> Result<usize>
            {
                if (entry.name.view() == name)
                {
                    listed = entry.metadata.type == fs::NodeType::symlink;
                }
                return usize{1};
            }
        )
        && listed
    );
    CHECK(service.close(dir.value()) && service.close(file.value()));
    CHECK(!service.readlinkat(posix::at_FDCWD, "/dev/fd/" + name, link));
    constexpr std::string_view aliases[]{"/dev/stdin", "/dev/stdout", "/dev/stderr"};
    for (int i = 0; i < 3; ++i)
    {
        const auto saved = service.duplicate(i, 10);
        auto source = service.open("/dev/null", posix::o_RDWR);
        CHECK(source);
        if (source.value() != i)
        {
            CHECK(service.duplicate_to(source.value(), i) && service.close(source.value()));
        }
        const auto reopened = service.open(aliases[i], posix::o_RDWR);
        CHECK(reopened && service.fstat(reopened.value()).value().attributes.inode == 3);
        CHECK(service.close(reopened.value()) && service.close(i));
        CHECK(service.open(aliases[i], posix::o_RDONLY).status().code() == StatusCode::not_found);
        if (saved)
        {
            CHECK(service.duplicate_to(saved.value(), i) && service.close(saved.value()));
        }
    }
    // A directory whose name does not fit must not shorten the file's path.
    const auto deep = "/" + std::string(100, 'd');
    CHECK(kernel.vfs().create(deep, fs::NodeType::directory));
    CHECK(kernel.vfs().create(deep + "/file", fs::NodeType::regular));
    dir = service.open(deep, posix::o_DIRECTORY);
    CHECK(dir);
    file = service.openat(dir.value(), "file", posix::o_RDONLY);
    CHECK(file);
    const auto read = service.readlinkat(posix::at_FDCWD, "/proc/self/fd/" + std::to_string(file.value()), link);
    CHECK(
        read && std::string_view(reinterpret_cast<const char*>(link.data()), read.value()) == deep + "/file"
        && service.close(file.value()) && service.close(dir.value())
    );
    const auto check = [](std::string_view name, std::string_view prefix)
    {
        auto* node = kernel_procfs.root().lookup(name);
        CHECK(node);
        auto read = node->read(0, 512);
        CHECK(read);
        const std::string_view text{reinterpret_cast<const char*>(read.value().data.data()), read.value().size};
        CHECK(text.starts_with(prefix));
    };
    auto& cpu = smp::cpu_time[0];
    cpu.transition(smp::CpuTime::Mode::idle, [] { return u64{0}; });
    cpu.end_idle_wait();
    mock::uptime = 100'000'000;
    check("stat", "cpu  0 0 5 5 0 0 0 0 0 0\ncpu0 0 0 5 5 ");
    check("uptime", "0.10 0.05\n");
    // Collection stalls for 15 ms after reading uptime, with CPU 0 busy.
    mock::uptime += 10'000'000;
    mock::delay = 15'000'000;
    check("stat", "cpu  0 0 7 5 0 0 0 0 0 0\ncpu0 0 0 7 5 ");
    check("uptime", "0.12 0.05\n");
    mock::uptime = 3000000042;
    kernel.scheduler().set_accounting_clock(nullptr);
}

void proc_exit(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    auto& service = kernel.posix();
    const auto parent = service.getpid();
    const auto child = service.fork(parent);
    CHECK(child);
    auto* target = scheduler.find(child.value());
    auto* process = scheduler.find(parent);
    const auto bytes = process->io_totals().wchar;
    target->leader().io.complete(true, 29);
    const auto base = "/proc/" + std::to_string(child.value());
    auto old = service.open(base + "/status", 0);
    auto handle = scheduler.create_pidfd(parent, child.value(), 0);
    CHECK(old && handle);
    const auto claim =
        scheduler.claim_transition(child.value(), scheduler.kernel_claimer(0), sched::GroupTransition::exit);
    CHECK(claim.outcome == sched::SchedulerState::ClaimOutcome::claimed);
    std::array<std::byte, 512> data{};
    // The frozen image stays readable until its memory is torn down.
    auto frozen = service.open(base + "/status", 0);
    CHECK(frozen && service.read(frozen.value(), data) && service.close(frozen.value()));
    CHECK(scheduler.exit_process(child.value(), 0));
    CHECK(!service.read(old.value(), data) && service.close(old.value()));
    auto zombie = service.open(base + "/status", 0);
    CHECK(zombie);
    auto n = service.read(zombie.value(), data);
    CHECK(
        n
        && std::string_view(reinterpret_cast<const char*>(data.data()), n.value()).find("Z (zombie)")
               != std::string_view::npos
    );
    CHECK(scheduler.wait_process(parent, child.value()));
    CHECK(process->io_totals().wchar == bytes + 29);
    CHECK(!service.read(zombie.value(), data) && service.close(zombie.value()));
    auto info = service.open("/proc/self/fdinfo/" + std::to_string(handle.value()), 0);
    CHECK(info);
    n = service.read(info.value(), data);
    CHECK(
        n
        && std::string_view(reinterpret_cast<const char*>(data.data()), n.value()).find("Pid:\t-1\n")
               != std::string_view::npos
    );
    CHECK(service.close(info.value()) && service.close(handle.value()));
}

void proc_watch(Kernel& kernel, const arch::CpuContext& context)
{
    auto& service = kernel.posix();
    auto& scheduler = kernel.scheduler();
    const auto pid = service.getpid();
    auto* process = scheduler.find(pid);
    CHECK(process);
    auto* dir = kernel_procfs.root().lookup(std::to_string(pid));
    CHECK(dir && dir->retain());
    const auto read = [](fs::Node* file)
    {
        CHECK(file);
        const auto data = file->read(0, 4096);
        CHECK(data);
        return std::string(reinterpret_cast<const char*>(data.value().data.data()), data.value().size);
    };
    const auto info = [&](i32 fd) { return read(dir->lookup("fdinfo")->lookup(std::to_string(fd))); };
    const auto link = [&](i32 fd) { return read(dir->lookup("fd")->lookup(std::to_string(fd))); };
    CHECK(read(dir->lookup("root")) == "/" && read(dir->lookup("cwd")) == "/");
    CHECK(service.chdir("/dev") && read(dir->lookup("cwd")) == "/dev" && service.chdir("/"));
    auto* adjustment = dir->lookup("oom_score_adj");
    CHECK(adjustment && adjustment->retain());
    const auto image = process->address_space_id();
    process->set_address_space_id(image + 1);
    CHECK(!adjustment->write(0, std::as_bytes(std::span{"1", 1})));
    process->set_address_space_id(image);
    CHECK(read(adjustment) == "0\n");
    adjustment->release();
    process->set_command("/bin/report", "report");
    CHECK(read(dir->lookup("exe")) == "/bin/report");
    const auto pipe = service.pipe(posix::o_CLOEXEC);
    CHECK(pipe);
    const auto ends = pipe.value();
    const auto file = service.fstat(ends[0]);
    CHECK(file);
    auto inode = std::to_string(file.value().attributes.inode);
    CHECK(link(ends[0]) == "pipe:[" + inode + "]" && link(ends[1]) == link(ends[0]));
    CHECK(info(ends[0]).find("ino:\t" + inode + "\n") != std::string::npos);
    CHECK(info(ends[1]).find("flags:\t02000001\n") != std::string::npos);
    CHECK(service.close(ends[0]) && service.close(ends[1]));
    const auto event = scheduler.create_desktop_object(sched::DesktopKind::eventfd, 17, true);
    CHECK(event);
    const auto counter = service.install_desktop(event.value(), false, false);
    CHECK(counter && link(counter.value()) == "anon_inode:[eventfd]");
    CHECK(info(counter.value()).find("eventfd-count: 11\n") != std::string::npos);
    const auto make = [&](sched::DesktopKind kind)
    {
        const auto object = scheduler.create_desktop_object(kind);
        CHECK(object);
        auto installed = service.install_desktop(object.value(), true, false);
        CHECK(installed);
        return installed.value();
    };
    const auto epoll = make(sched::DesktopKind::epoll);
    CHECK(
        scheduler
            .epoll_control(service.pin(epoll).id(), 1, service.pin(counter.value()).id(), counter.value(), 1, 0x1234)
    );
    CHECK(link(epoll) == "anon_inode:[eventpoll]" && info(epoll).find(" data: 1234  pos:0 ino:") != std::string::npos);
    CHECK(service.close(epoll) && service.close(counter.value()));
    const auto signalfd = make(sched::DesktopKind::signalfd);
    CHECK(scheduler.signalfd_set_mask(service.pin(signalfd).id(), {{4, 0}}));
    CHECK(info(signalfd).find("sigmask:\t0000000000000004\n") != std::string::npos);
    CHECK(service.close(signalfd));
    const auto timer = make(sched::DesktopKind::timerfd);
    CHECK(scheduler.timerfd_settime(service.pin(timer).id(), {0}, 1, 1'000'000'000));
    CHECK(info(timer).find("it_interval: (1, 0)") != std::string::npos);
    CHECK(info(timer).find("ticks: 0\n") == std::string::npos);
    CHECK(service.close(timer));

    namespace n = fs::notify;
    auto notify = n::create(nullptr, {}, 0, false);
    CHECK(notify);
    auto observer = service.install_desktop(notify.value(), true, false);
    CHECK(observer);
    CHECK(n::add(notify.value(), {&kernel, 99}, &kernel.vfs(), 0, n::access, n::detach_sequence, true));
    CHECK(
        n::add(
            notify.value(),
            {&kernel, reinterpret_cast<uptr>(&kernel)},
            &kernel.vfs(),
            0,
            n::modify,
            n::detach_sequence
        )
    );
    const auto watches = info(observer.value());
    CHECK(watches.find("inotify wd:1 ino:63 mask:1") != std::string::npos);
    CHECK(watches.find("inotify wd:2 mask:2") != std::string::npos);
    CHECK(service.close(observer.value()));
    const auto pidfd = scheduler.create_pidfd(pid, pid, 0);
    CHECK(pidfd && link(pidfd.value()) == "anon_inode:[pidfd]");
    CHECK(info(pidfd.value()).find("Pid:\t" + std::to_string(pid) + "\n") != std::string::npos);
    CHECK(service.close(pidfd.value()));
    const auto pair = service.unix_socketpair(0);
    CHECK(pair);
    const auto socket = pair.value()[0];
    const auto socket_status = service.fstat(socket);
    CHECK(socket_status);
    inode = std::to_string(socket_status.value().attributes.inode);
    CHECK(link(socket) == "socket:[" + inode + "]");
    auto* net = kernel_procfs.root().lookup("net");
    CHECK(net && read(net->lookup("unix")).find(" 03 " + inode + "\n") != std::string::npos);
    CHECK(service.close(socket) && service.close(pair.value()[1]));
    auto tcp = service.open("/proc/net/tcp", 0);
    std::array<std::byte, 96> line{};
    CHECK(tcp && service.read(tcp.value(), line) && service.close(tcp.value()));
    const auto mounted = read(kernel_procfs.root().lookup("mounts"));
    CHECK(mounted.find(" /proc proc ro ") != std::string::npos && mounted.find(" /dev devfs rw ") != std::string::npos);
    auto mounts = service.open("/proc/mounts", 0);
    CHECK(mounts && service.read(mounts.value(), line) && service.close(mounts.value()));

    const auto other = scheduler.create_user_process("probe", context);
    CHECK(other);
    auto* target = scheduler.find(other.value());
    target->set_credentials({.uid = 33, .gid = 33, .euid = 33, .egid = 33});
    auto* peer = kernel_procfs.root().lookup(std::to_string(other.value()));
    CHECK(peer && peer->retain());
    CHECK(read(peer->lookup("status")).find("Uid:\t33") != std::string::npos);
    CHECK(!peer->lookup("io")->read(0, 32) && !peer->lookup("cwd")->read_link(line));
    CHECK(!peer->lookup("fdinfo")->list() && !peer->lookup("smaps_rollup")->read(0, 32));
    auto* old = peer->lookup("stat");
    CHECK(old->retain() && old->read(0, 16));
    target->resources().replacing_image = true;
    CHECK(!old->read(16, 128));
    target->set_address_space_id(target->address_space_id() + 10000);
    target->resources().replacing_image = false;
    CHECK(!old->read(16, 128) && !old->query_metadata() && old->release());
    CHECK(peer->release() && dir->release());

    // Time just the provider, including PID and file lookup. A shared host
    // cannot supply a pass/fail deadline for a guest.
    alignas(4096) static std::array<std::byte, 512 * 4096> backing{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<512> metadata;
    static native::NativePagePool pool;
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(backing.data()),
        backing.size(),
        memory::RegionType::usable
    };
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(pool.activate(frames, native::NativePagePool::Source::linker_reserved, 512));
    std::array<std::string, 100> names;
    for (auto& name : names)
    {
        auto made = scheduler.create_user_process("sample", context);
        CHECK(made);
        auto* task = scheduler.find(made.value());
        task->set_credentials(service.user_credentials());
        auto& pages = task->resources().native_pages;
        CHECK(pages.reserve(pool, 256));
        for (usize i = 0; i < 256; ++i)
        {
            hw::PageMapping page{.virtual_address = hw::user_begin + i * hw::page_size, .flags = hw::page_read};
            if (i == 0)
            {
                page.shm = hw::PageMapping::shm_revoked | hw::page_read;
                page.flags = 0;
            }
            else if (i == 1)
            {
                page.flags = 0;
                page.deferred = hw::PageMapping::demand_zero | hw::page_write;
            }
            else if (i == 2)
            {
                page.flags |= hw::page_execute;
            }
            CHECK(pages.push_back(page));
        }
        name = std::to_string(made.value());
    }
    auto* mapped = kernel_procfs.root().lookup(names.front());
    CHECK(mapped && read(mapped->lookup("statm")) == "256 254 0 1 0 1 0\n");
    CHECK(read(mapped->lookup("smaps_rollup")).find("1016 kB") != std::string::npos);
    const auto start = std::clock();
    usize bytes = 0;
    for (const auto& name : names)
    {
        auto group = kernel_procfs.root().lookup_child_retained(name);
        CHECK(group);
        for (auto path : {"stat", "status", "statm", "comm", "cmdline", "io"})
        {
            auto node = group.value()->lookup_child_retained(path);
            CHECK(node);
            auto data = node.value()->read(0, 4096);
            CHECK(data && node.value()->release());
            bytes += data.value().size;
        }
        CHECK(group.value()->release());
    }
    std::printf(
        "PROC_WATCH_MODEL processes=100 pages_each=256 files=600 bytes=%zu cpu_us=%.1f\n",
        bytes,
        1e6 * (std::clock() - start) / CLOCKS_PER_SEC
    );
    for (const auto& name : names)
    {
        CHECK(scheduler.find(std::stoul(name))->resources().native_pages.clear());
    }
}

int main(int argc, char** argv)
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    auto first = kernel.scheduler().create_user_process("advance-tid", context);
    CHECK(first && kernel.scheduler().create_thread(first.value(), context));
    auto earlier_child = kernel.posix().fork(first.value());
    CHECK(earlier_child);
    auto made = kernel.scheduler().create_user_process("process-adapter", context);
    CHECK(kernel.posix().activate(0));
    mock::uptime = 50'000'000;
    kernel.scheduler().set_accounting_clock([]() noexcept { return mock::uptime; });
    CHECK(made && kernel.posix().activate(made.value()));
    procfs_idle(kernel);
    if (argc == 2 && std::string_view{argv[1]} == "--standard-streams")
    {
        std::puts("PASS hosted devfs and procfs standard descriptor links");
        return 0;
    }
    proc_exit(kernel);
    CHECK(kernel.posix().set_identity(0x12345678, 0x76543210));
    auto pid = made.value();
    CHECK(kernel.scheduler().reparent_children(first.value(), pid));
    waitid_rv32(kernel, pid, earlier_child.value());
    profile<lu::Profile::i386>(kernel, pid, 7, {4, 6, 5, 1});
    profile<lu::Profile::x86_64>(kernel, pid, 14, {9, 10, 11, 5});
    profile<lu::Profile::aarch64>(kernel, pid, 8, {0, 1, 2, 3});
    profile<lu::Profile::arm32>(kernel, pid, 7, {0, 1, 2, 3});
    profile<lu::Profile::rv64>(kernel, pid, 17, {10, 11, 12, 13});
    profile<lu::Profile::rv32>(kernel, pid, 17, {10, 11, 12, 13});
    profile<lu::Profile::loongarch64>(kernel, pid, 11, {4, 5, 6, 7});
    profile<lu::Profile::mips>(kernel, pid, 2, {4, 5, 6, 7});
    profile<lu::Profile::mips64>(kernel, pid, 2, {4, 5, 6, 7});
    profile<lu::Profile::ppc>(kernel, pid, 0, {3, 4, 5, 6});

    // A backend refusal consumed CPU time without executing user code.
    native::runtime_kernel = &kernel;
    auto& scheduler = kernel.scheduler();
    scheduler.set_accounting_clock([]() noexcept { return mock::entry_clock; });
    CHECK(kernel.posix().activate(0) && kernel.posix().activate(pid));
    auto& process = *scheduler.find(pid);
    auto& thread = *scheduler.current_thread();
    const auto before = scheduler.cpu_usage(process, 0);
    const auto user = thread.user_ns;
    CHECK(!native::enter_unlocked(process.resources().native_space, thread.native_frame, {}, {}, pid, thread.tid));
    const auto after = scheduler.cpu_usage(process, 0);
    CHECK(!thread.user_since_ns && thread.user_ns == user && after.user == before.user);
    CHECK(after.system == before.system + 50000);

    // A sibling samples the split while the backend result is still unknown.
    using Entry = sched::SchedulerState::UserEntry;
    for (auto outcome : {Entry::trapped, Entry::refused})
    {
        const auto start = scheduler.cpu_usage(process, 0);
        const auto total = scheduler.process_cpu_ns(process);
        const auto local = scheduler.cpu_usage(process, 1);
        scheduler.account_user_mode(Entry::begin);
        mock::entry_clock += 10'000'000;
        const auto pending = scheduler.cpu_usage(process, 0);
        CHECK(pending.user == start.user && pending.system == start.system);
        const auto current = scheduler.cpu_usage(process, 1);
        CHECK(current.user == local.user && current.system == local.system);
        CHECK(scheduler.process_cpu_ns(process) == total + 10'000'000);
        scheduler.account_user_mode(outcome);
        const auto settled = scheduler.cpu_usage(process, 0);
        CHECK(settled.user == start.user + (outcome == Entry::trapped ? 10'000'000 : 0));
        CHECK(settled.system == start.system + (outcome == Entry::refused ? 10'000'000 : 0));
    }

    // A thread that never traps is charged while it runs, once, and never backwards.
    for (auto outcome : {Entry::trapped, Entry::refused})
    {
        const auto start = scheduler.cpu_usage(process, 0);
        const auto local = scheduler.thread_usage(process, thread);
        scheduler.account_user_mode(Entry::begin);
        for (u64 step = 1; step <= 3; ++step)
        {
            mock::entry_clock += 2'000'000'000;
            const auto running = scheduler.cpu_usage(process, 0);
            CHECK(running.user == start.user + step * 2'000'000'000 && running.system == start.system);
            CHECK(scheduler.thread_usage(process, thread).user == local.user + step * 2'000'000'000);
        }
        mock::entry_clock += 3'000'000;
        const auto pending = scheduler.cpu_usage(process, 0);
        CHECK(pending.user == start.user + 6'000'000'000 && pending.system == start.system);
        // An immediate trap before the last reading is part of what was read.
        scheduler.account_user_mode(outcome, mock::entry_clock - 5'000'000);
        const auto settled = scheduler.cpu_usage(process, 0);
        const u64 user = outcome == Entry::trapped ? 3'000'000 : 0;
        CHECK(settled.user == pending.user + user && settled.system == start.system + 3'000'000 - user);
    }

    // A later refusal still accounts through the last successful immediate trap.
    const auto before_batch = scheduler.cpu_usage(process, 0);
    scheduler.account_user_mode(Entry::begin);
    mock::entry_clock += 400;
    const auto last = mock::entry_clock;
    mock::entry_clock += 100;
    scheduler.account_user_mode(Entry::refused, last);
    const auto after_batch = scheduler.cpu_usage(process, 0);
    CHECK(after_batch.user == before_batch.user + 400 && after_batch.system == before_batch.system + 100);

    // A usage reader runs after the trap timestamp but before the task lock.
    static auto* owner = &scheduler;
    static auto* group = &process;
    static bool closing{};
    static sched::CpuUsage observed{};
    scheduler.set_accounting_clock(
        []() noexcept
        {
            const auto sampled = mock::entry_clock;
            if (closing)
            {
                closing = false;
                mock::entry_clock += 20'000'000;
                observed = owner->cpu_usage(*group, 0);
            }
            return sampled;
        }
    );
    const auto start = scheduler.cpu_usage(process, 0);
    scheduler.account_user_mode(Entry::begin);
    mock::entry_clock += 5'000'000;
    closing = true;
    scheduler.account_user_mode(Entry::trapped);
    const auto settled = scheduler.cpu_usage(process, 0);
    CHECK(observed.user == start.user && observed.system == start.system);
    CHECK(settled.user == start.user + 5'000'000 && settled.system == start.system + 20'000'000);
    proc_watch(kernel, context);
}

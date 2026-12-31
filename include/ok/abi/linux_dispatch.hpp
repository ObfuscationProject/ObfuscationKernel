#pragma once

#include "ok/abi/linux_desktop.hpp"
#include "ok/abi/linux_mmsg.hpp"
#include "ok/abi/linux_socketpair.hpp"
#include "ok/abi/linux_tcp_data.hpp"

namespace ok::abi::linux_user
{
// Preserve the first generated row on profiles with syscall aliases.
template <Profile P>
struct LinuxNumbers
{
    static constexpr u32 base = P == Profile::mips ? 4000 : P == Profile::mips64 ? 5000 : 0;
    static constexpr u32 splice = P == Profile::i386     ? 313
                                  : P == Profile::x86_64 ? 275
                                  : P == Profile::arm32  ? 340
                                  : P == Profile::ppc    ? 283
                                  : P == Profile::mips   ? 4304
                                  : P == Profile::mips64 ? 5263
                                                         : 76;
    // rv32 only exposes time64 clocks.
    static constexpr u32 gettimeofday =
        P == Profile::rv32                                                                     ? unavailable_number
        : P == Profile::x86_64                                                                 ? 96
        : P == Profile::mips64                                                                 ? 5094
        : P == Profile::mips || P == Profile::i386 || P == Profile::arm32 || P == Profile::ppc ? base + 78
                                                                                               : 169;
    static constexpr u32 clone3 = base + 435;
    static constexpr u32 epoll_pwait2 = base + 441;
    static constexpr auto operations = []() consteval
    {
        std::array<Operation, 512> table{};
        table.fill(Operation::count);
        for (usize i = 0; i < static_cast<usize>(Operation::count); ++i)
        {
            const auto operation = static_cast<Operation>(i);
            const auto number = Codec<P>::syscall_number(operation);
            if (!number || operation == Operation::arm_set_tls)
            {
                continue;
            }
            auto& row = table[*number - base];
            if (row == Operation::count)
            {
                row = operation;
            }
        }
        return table;
    }();

    [[nodiscard]] static constexpr Operation lookup(u64 number) noexcept
    {
        if constexpr (constexpr auto tls = Codec<P>::syscall_number(Operation::arm_set_tls); tls.has_value())
        {
            if (number == *tls)
            {
                return Operation::arm_set_tls;
            }
        }
        const auto offset = number - base;
        return offset < operations.size() ? operations[offset] : Operation::count;
    }
};

// One profile-specific row covers generated operations and overlapping ABI extensions.
// The descriptor, socketcall selector and user arguments are still checked by their owners.
template <Profile P>
class ClassifiedCall
{
    using Numbers = LinuxNumbers<P>;
    using D = DesktopCodec<P>;

    struct Row
    {
        Operation operation{Operation::count};
        TcpCall socket{};
        bool desktop{}, credentials{}, restart{}, batch{}, pair{};
    };

    static constexpr auto rows = []() consteval
    {
        std::array<Row, 512> result{};
        for (u32 i = 0; i < result.size(); ++i)
        {
            auto& row = result[i];
            const u32 number = Numbers::base + i;
            const auto op = Numbers::operations[i];
            row.operation = op;
            row.socket = tcp_call<P>(number);
            row.batch = batch_numbers<P>.matches(number);
            row.pair = number == SocketPairCodec<P>::numbers.direct;
            row.credentials = op >= Operation::setuid && op <= Operation::getresgid32;
            row.restart = row.batch || number == D::flock;
            switch (op)
            {
                case Operation::read:
                case Operation::readv:
                case Operation::write:
                case Operation::writev:
                case Operation::ioctl:
                case Operation::fcntl:
                case Operation::fcntl64:
                case Operation::pread64:
                case Operation::pwrite64:
                case Operation::sendfile:
                case Operation::sendfile64:
                case Operation::copy_file_range:
                case Operation::open:
                case Operation::openat:
                case Operation::creat:
                case Operation::fork:
                case Operation::vfork:
                case Operation::clone:
                case Operation::wait4:
                case Operation::waitid:
                case Operation::semop:
                case Operation::semtimedop:
                case Operation::semtimedop_time64:
                case Operation::msgsnd:
                case Operation::msgrcv:
                case Operation::ipc:
                case Operation::futex:
                case Operation::futex_time64:
                case Operation::mq_timedsend:
                case Operation::mq_timedreceive:
                case Operation::mq_timedsend_time64:
                case Operation::mq_timedreceive_time64:
                    row.restart = true;
                    break;
                default:
                    break;
            }
        }
        result[Numbers::splice - Numbers::base].restart = true;
        for (const u32 number :
             {D::epoll_create,
              D::epoll_create1,
              D::epoll_ctl,
              D::epoll_wait,
              D::epoll_pwait,
              Numbers::epoll_pwait2,
              D::eventfd,
              D::eventfd2,
              D::flock,
              D::mremap,
              D::timerfd_create,
              D::timerfd_settime,
              D::timerfd_gettime,
              D::timerfd_settime64,
              D::timerfd_gettime64,
              D::signalfd,
              D::signalfd4})
        {
            if (D::available(number))
            {
                result[number - Numbers::base].desktop = true;
            }
        }
        return result;
    }();

public:
    constexpr ClassifiedCall() = default;

    explicit constexpr ClassifiedCall(u64 number)
        : number_(number)
    {
        const u64 offset = number - Numbers::base;
        if (offset < rows.size())
        {
            row_ = rows[offset];
        }
        else
        {
            row_.operation = Numbers::lookup(number);
        }
    }

    [[nodiscard]] constexpr u64 number() const
    {
        return number_;
    }

    [[nodiscard]] constexpr Operation operation() const
    {
        return row_.operation;
    }

    [[nodiscard]] constexpr TcpCall socket() const
    {
        return row_.socket;
    }

    [[nodiscard]] constexpr bool socket_family() const
    {
        return row_.socket != TcpCall::none || row_.pair;
    }

    [[nodiscard]] constexpr bool desktop() const
    {
        return row_.desktop;
    }

    [[nodiscard]] constexpr bool credentials() const
    {
        return row_.credentials;
    }

    [[nodiscard]] constexpr bool restart() const
    {
        return row_.restart;
    }

    [[nodiscard]] constexpr bool batch() const
    {
        return row_.batch;
    }

    // Match aliases as well as the canonical row, never an unavailable signature.
    [[nodiscard, gnu::always_inline]] constexpr bool is(Operation operation) const
    {
        if (operation == Operation::count)
        {
            return false;
        }
        const auto n = Codec<P>::profile.numbers[static_cast<usize>(operation)];
        return n != unavailable_number && row_.operation == Numbers::lookup(n);
    }

private:
    u64 number_{~u64{0}};
    Row row_{};
};
} // namespace ok::abi::linux_user

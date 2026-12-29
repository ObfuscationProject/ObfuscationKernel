#pragma once

#include "ok/abi/linux_user.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"

namespace ok::user::native
{
// A nonzero flock operation selects whole-file locking.
i64 blocking_lock(
    sched::SchedulerState& scheduler,
    sched::ProcessControlBlock& process,
    sched::PinnedDescription& pin,
    i32 fd,
    sched::RecordLock request,
    u32 flock,
    bool& complete
);

template <abi::linux_user::Profile Profile>
struct RecordLockCodec
{
    using P = abi::linux_user::Profile;
    using Codec = abi::linux_user::Codec<Profile>;
    static constexpr bool mips = Profile == P::mips || Profile == P::mips64;
    static constexpr bool narrow = Codec::profile.word_bytes == 4;
    static constexpr u32 get = mips ? 14 : 5;
    static constexpr u32 get64 = mips ? 33 : 12;

    static constexpr bool wide_command(u32 command)
    {
        return narrow && command >= get64 && command <= get64 + 2;
    }

    static constexpr bool matches(u32 command, bool fcntl64)
    {
        return ((fcntl64 || !narrow) && command >= 36 && command <= 38) || command == get || command == 6
               || command == 7 || (fcntl64 && wide_command(command));
    }

    template <class Read, class Write, class Relative = std::nullptr_t>
    static i64 run(
        sched::SchedulerState& scheduler,
        posix::PosixService& posix,
        sched::ProcessControlBlock& process,
        i32 fd,
        u32 command,
        bool& complete,
        Read read,
        Write write,
        Relative relative = nullptr,
        sched::PinnedDescription* retained = nullptr,
        i64 position_base = 0
    )
    {
        const bool ofd = command >= 36 && command <= 38;
        const bool query = command == 36 || command == get || command == get64;
        const bool wait = command == 38 || command == 7 || command == get64 + 2;
        const usize width = narrow && !ofd && !wide_command(command) ? 4 : 8;
        const usize start = width == 4 || Profile == P::i386 ? 4 : 8;
        const usize pid = start + width * 2;
        const usize size = Profile == P::mips && width == 4 ? 36 : start == 8 ? 32 : pid + 4;
        std::array<u8, 36> data{};
        if (!read(std::span<u8>{data}.first(size)))
        {
            return -14;
        }
        auto field = [&](usize offset, usize length, u64 value = 0, bool output = false)
        {
            u64 result{};
            for (usize i = 0; i < length; ++i)
            {
                const auto shift = (Codec::profile.big_endian ? length - 1 - i : i) * 8;
                if (output)
                {
                    data[offset + i] = static_cast<u8>(value >> shift);
                }
                else
                {
                    result |= u64{data[offset + i]} << shift;
                }
            }
            return result;
        };
        auto number = [&](usize offset) -> i64
        {
            const auto value = field(offset, width);
            return width == 4 ? static_cast<i32>(value) : static_cast<i64>(value);
        };
        const auto type = static_cast<u16>(field(0, 2));
        const auto whence = field(2, 2);
        if ((ofd && field(pid, 4)) || type > 2 || (query && !ofd && type == 2) || whence > 2)
        {
            return -22;
        }
        auto local = retained ? sched::PinnedDescription{} : scheduler.pin_descriptor(process.resources(), fd, true);
        auto& pin = retained ? *retained : local;
        if (!pin)
        {
            return -9;
        }
        if (!query && ((type == 0 && !pin->readable) || (type == 1 && !pin->writable)))
        {
            return -9;
        }
        i64 base{};
        if (whence == 1)
        {
            if constexpr (!std::is_same_v<Relative, std::nullptr_t>)
            {
                return relative(pin, data);
            }
            if (retained)
            {
                base = position_base;
            }
            else
            {
                const sched::DescriptionPositionGuard position(scheduler.position_lock(pin.get()));
                base = static_cast<i64>(pin->offset);
            }
        }
        else if (whence == 2)
        {
            const auto info = posix.fstat(pin);
            if (!info)
            {
                return -syscall::ErrnoMapper::errno_for(info.status());
            }
            base = static_cast<i64>(info.value().size);
        }
        i64 first{}, last = __INT64_MAX__;
        if (__builtin_add_overflow(base, number(start), &first))
        {
            return -75;
        }
        if (first < 0)
        {
            return -22;
        }
        const auto length = number(start + width);
        if (length < 0)
        {
            last = first - 1;
            first += length;
            if (first < 0)
            {
                return -22;
            }
        }
        else if (length && __builtin_add_overflow(first, length - 1, &last))
        {
            return -75;
        }
        sched::RecordLock
            request{sched::lock_file_key(pin.id(), *pin.get()), process.pid(), &process.resources(), first, last, type};
        if (ofd)
        {
            request.pid = ~u64{};
            request.owner = pin.get();
        }
        // An unlocked OFD probe must never enter the unlock path.
        if (query && type == 2)
        {
            return write(std::span<const u8>{data}.first(size)) ? 0 : -14;
        }
        if (wait)
        {
            return blocking_lock(scheduler, process, pin, fd, request, 0, complete);
        }
        const auto result = scheduler.record_lock(request, query, false, &process.resources(), fd, pin.id());
        if (!result)
        {
            if (result.code() == StatusCode::busy)
            {
                return -35;
            }
            if (result.code() == StatusCode::no_memory)
            {
                return -37;
            }
            return -syscall::ErrnoMapper::errno_for(result);
        }
        if (!query)
        {
            return 0;
        }
        field(0, 2, request.type, true);
        if (request.owner)
        {
            if (width == 4
                && (request.first > __INT32_MAX__ || (request.last != __INT64_MAX__ && request.last > __INT32_MAX__)))
            {
                return -75;
            }
            field(2, 2, 0, true);
            field(start, width, request.first, true);
            field(start + width, width, request.last == __INT64_MAX__ ? 0 : request.last - request.first + 1, true);
            field(pid, 4, request.pid, true);
        }
        return write(std::span<const u8>{data}.first(size)) ? 0 : -14;
    }
};
} // namespace ok::user::native
